# Каталог проблем и технических решений (`PROBLEMS_AND_SOLUTIONS`)

Документ представляет собой полный инженерный post-mortem всех критических багов, обнаруженных и устранённых в ходе разработки и живого аппаратного запуска на реальном **MacBook Air M2 (`Mac14,2` / `T8112`)** и предполётного аудита **M4 Max (`Mac16,5` / `T6041`)**. Для каждой проблемы зафиксированы симптомы, первопричина, точный фикс (с коммитами/файлами) и правило предотвращения регрессий.

---

## Оглавление багов

1. [30-битная инверсия цветов дисплея DCP (`x2r10g10b10`) -> EL2 shadow-блиттер `0xc15`](#1-30-битная-инверсия-цветов-дисплея-dcp-x2r10g10b10--el2-shadow-блиттер-0xc15)
2. [`hv_win_mtp.c`: падение `iovad_init` из-за невыровненной базы `< 32 MiB` (`1987c4a`)](#2-hv_win_mtpc-падение-iovad_init-из-за-невыровненной-базы--32-mib-1987c4a)
3. [`rtkit.c`: зависание старта MTP на `RTKIT_EP_OSLOG GetBuf` (`dababe7`)](#3-rtkitc-зависание-старта-mtp-на-rtkit_ep_oslog-getbuf-dababe7)
4. [`P_REBOOT` без остановки SMC/MTP/xHCI/ANS откатывал M2 в macOS (`30726f9`, `d108569`)](#4-p_reboot-без-остановки-smcmtpxhcians-откатывал-m2-в-macos-30726f9-d108569)
5. [Зависание MTP RTKit при тёплом `exit-guest -> boot-uefi` -> warm re-attach (`d108569`)](#5-зависание-mtp-rtkit-при-тёплом-exit-guest---boot-uefi--warm-re-attach-d108569)
6. [Устаревший EDK2 `DsdtT8112.asl` с `_STA=0` на `AINP`/`ANS0` -> регенерация `asi-acpigen`](#6-устаревший-edk2-dsdtt8112asl-с-_sta0-на-ainpans0--регенерация-asi-acpigen)
7. [`AppleInput` `Code 31 / 0xC00000BB`: отказ `WdfTimerCreate` на периодическом passive-таймере](#7-appleinput-code-31--0xc00000bb-отказ-wdftimercreate-на-периодическом-passive-таймере)
8. [WinPE `VHF\HID_DEVICE_SYSTEM_VHF` `0xC0000494`: отсутствие `MsHidKmdf.inf` / `mshidkmdf` в `boot.wim`](#8-winpe-vhfhid_device_system_vhf-0xc0000494-отсутствие-mshidkmdfinf--mshidkmdf-в-bootwim)
9. [Трекпад Apple M2/M3/M4: нативный репорт `MTP_REPORT_ID=0x75` vs boot mouse `0x02`](#9-трекпад-apple-m2m3m4-нативный-репорт-mtp_report_id0x75-vs-boot-mouse-0x02)
10. [Встроенная клавиатура: очистка TLC 1 + `AsiKbdVhfWriteReport` и «молчаливое» поле Setup при живом `kbdclass`](#10-встроенная-клавиатура-очистка-tlc-1--asikbdvhfwritereport-и-молчаливое-поле-setup-при-живом-kbdclass)
11. [`AppleAns` `Code 10 / 0xC00000C2` (`STATUS_ADAPTER_HARDWARE_ERROR`) — 5 последовательных первопричин](#11-appleans-code-10--0xc00000c2-status_adapter_hardware_error--5-последовательных-первопричин)
12. [Дополнительные критические фиксы EL2-стабильности (WFI, PMU, FIQ, DART)](#12-дополнительные-критические-фиксы-el2-стабильности-wfi-pmu-fiq-dart)

---

## 1. 30-битная инверсия цветов дисплея DCP (`x2r10g10b10`) -> EL2 shadow-блиттер `0xc15`

- **Симптом:** На встроенном дисплее Retina (M1–M4, `ba.video.depth & 0xFF == 30`) экран UEFI и Windows 11 Setup отображался с искажёнными кислотно-зелёными/синими цветами (проблема `F-44`).
- **Первопричина:** Аппаратный сканаут Apple DCP работает в 30-битном формате **`x2r10g10b10`** (`R[29:20]`, `G[19:10]`, `B[9:0]`), тогда как `bootmgfw.efi`, `winload.efi` и `BasicDisplay.sys` жёстко требуют 32-битный 8-bpc **`BGRX8`**.
- **Решение (`5c703a7`):**
  - В EL2 добавлена proxy-команда **`P_HV_WIN_FB_SHADOW (0xc15)`** и функция `hv_win_fb_shadow_init()` / `hv_win_fb_shadow_tick()` в `unified-m1n1-win/src/hv/hv.c`.
  - Гостю через FDT `simple-framebuffer` выдаётся 16 MiB shadow-буфер `0xBD0000000` (`MAIR_IDX_NORMAL_NC` / WC), а реальный DCP буфер `0xBE18B0000` остаётся за EL2.
  - На каждом 1 мс тике EL2 проверяет 128 строк через 64-битный хеш `row_hash[y]` и конвертирует только изменённые строки через `bgrx8_to_x2r10g10b10()` (`(c << 2) | (c >> 6)`), обеспечивая 60–77 FPS с `<0.1 мс` накладных расходов и 100% точными цветами (фон Windows Setup `0x06000149` = `RGB(24,0,82)`, белый `0x3FFFFFFF`).
- **Защита от регрессии:** Проверка на реальном железе через `m2_win_inspect.py --hw30 --fb-addr 0xbe18b0000`; при выходе гостя shadow-блиттер чисто останавливается (`7cc8184`).

---

## 2. `hv_win_mtp.c`: падение `iovad_init` из-за невыровненной базы `< 32 MiB` (`1987c4a`)

- **Симптом:** При инициализации DockChannel MTP (`flags & 8`) функция `hv_win_mtp_init()` падала сразу после `dart_init_adt("/arm-io/dart-mtp", sid=1)` с ошибкой `HV WIN MTP: iovad_init failed`.
- **Первопричина:** В исходной реализации `m1n1` аллокатор виртуальных адресов ввода-вывода `iovad_init(base, limit)` требует выравнивания базового адреса по крупному блоку **`SZ_32M` (`0x2000000`)**. Первоначальный вызов `iovad_init(0x8000ULL, 0x2000000ULL)` нарушал это требование.
- **Решение (`1987c4a`):**
  ```c
  // Было:
  g_mtp.iovad = iovad_init(0x8000ULL, 0x2000000ULL);
  // Стало:
  g_mtp.iovad = iovad_init(0x2000000ULL, 0x20000000ULL);
  ```
- **Защита от регрессии:** Любые новые вызовы `iovad_init()` для DART-устройств в `unified-m1n1-win` обязаны использовать базу, кратную `SZ_32M` (`>= 0x2000000ULL`).

---

## 3. `rtkit.c`: зависание старта MTP на `RTKIT_EP_OSLOG GetBuf` (`dababe7`)

- **Симптом:** После успешной инициализации `dart-mtp` и старта `rtkit_boot()` сопроцессор MTP останавливался на середине загрузки, выводя `unknown oslog message ...`, и не открывал DockChannel HID-интерфейсы клавиатуры и трекпада.
- **Первопричина:** Прошивка MTP RTKit в процессе загрузки отправляет системный запрос `GetBuf` (`otype == 1`) на endpoint **`RTKIT_EP_OSLOG`** и синхронно ждёт ответа с выделенным DVA-буфером. Базовый `m1n1/src/rtkit.c` лишь логировал сообщение и не отправлял ответ.
- **Решение (`dababe7`):**
  - В `struct rtkit_dev` добавлен `struct rtkit_buffer oslog_bfr` (с освобождением в `rtkit_free()`).
  - В `rtkit_recv()` для `case RTKIT_EP_OSLOG` при `otype == 1`: если `dva_pfn == 0`, выделяется 16 KiB-выровненный DMA-буфер через `rtkit_alloc_buffer(rtk, &rtk->oslog_bfr, sz)` и немедленно возвращается ответ с `(1ULL << 56) | (pages << 48) | (dva >> 12)`.
  - После ответа MTP мгновенно завершает инициализацию и открывает интерфейсы `kbd_iface=2` и `mt_iface=1`.
- **Защита от регрессии:** Не сбрасывать патч `dababe7` при синхронизации `src/rtkit.c` с upstream `AsahiLinux/m1n1`.

---

## 4. `P_REBOOT` без остановки SMC/MTP/xHCI/ANS откатывал M2 в macOS (`30726f9`, `d108569`)

- **Симптом:** Вызов `m2_live_l2.py cold-reboot` (`P_REBOOT`) после работы с `flags=0xF` приводил к тому, что MacBook Air M2 вместо возврата в `m1n1` stub-контейнер самопроизвольно загружался в macOS (или зависал на раннем iBoot).
- **Первопричина:** При вызове `reboot()` в `src/proxy.c` активные сопроцессоры **ANS2 RTKit**, **MTP/SMC RTKit** и хост-контроллер **xHCI (Порт 1)** продолжали выполнять DMA / удерживать аппаратные состояния, что провоцировало аппаратный watchdog/panic на перезагрузке и срабатывание fallback-логики iBoot на основной том macOS.
- **Решение (`30726f9`, `d108569`):**
  - В `src/proxy.c` перед `reboot()` добавлен жёсткий порядок остановки всех активных устройств:
    ```c
    case P_REBOOT:
        hv_win_xhci_quiesce();
        hv_win_mtp_shutdown();
        hv_win_ans_quiesce();
        reboot();
        break;
    ```
  - `hv_win_ans_quiesce()` выполняет штатный NVMe Normal Shutdown (`NVME_CC_SHN_NORMAL` -> ожидание `CSTS.SHST_DONE`), `rtkit_sleep()` и `pmgr_reset("ANS"/"ANS2")`.
- **Защита от регрессии:** Любой новый bare-metal IOP/DMA handoff в `hv_win_*` обязан регистрировать свою `*_shutdown()` функцию в `case P_REBOOT`.

---

## 5. Зависание MTP RTKit при тёплом `exit-guest -> boot-uefi` -> warm re-attach (`d108569`)

- **Симптом:** Первый запуск `boot-uefi --flags 0xF` работал безупречно, но после `exit-guest` и повторного `boot-uefi` (без перезагрузки Mac) повторный `rtkit_boot()` на MTP зависал по таймауту.
- **Первопричина:** В первой версии `hv_win_mtp_quiesce()` (вызывалась при выходе из гостя) полностью выключала SMC/MTP RTKit и освобождала DART-буферы. Аппаратный MTP-сопроцессор M2 после софтового `rtkit_sleep()` без полного PMGR/холодного ресета не готов к повторной загрузке `tpmtfw`.
- **Решение (`d108569`):**
  - Разделены два сценария остановки:
    - **`hv_win_mtp_quiesce()` (на `exit-guest`):** маскирует IRQ DockChannel (`DC_IRQ_MASK = 0`, `aic_set_mask(dc_irq, true)`), ставит `g_mtp.active = false`, но **оставляет SMC + MTP RTKit + DART-MTP + `tpmtfw` живыми** (`g_mtp.booted = true`).
    - **`hv_win_mtp_shutdown()` (только на `P_REBOOT`):** делает полный teardown RTKit, DART, SMC и `iovad`.
  - При повторном `hv_win_mtp_init()` при `g_mtp.booted == true` срабатывает быстрый **warm re-attach**: очищается устаревший RX FIFO DockChannel, заново маппятся `irq`/`cfg`/`data` в Stage-2 — клавиатура и трекпад готовы за миллисекунды.
- **Защита от регрессии:** Всегда проверять тёплый цикл `boot-uefi -> exit-guest -> boot-uefi` перед релизом изменений в `hv_win_mtp.c`.

---

## 6. Устаревший EDK2 `DsdtT8112.asl` с `_STA=0` на `AINP`/`ANS0` -> регенерация `asi-acpigen`

- **Симптом:** В Windows Setup (WinPE) устройства `AINP` (клавиатура/трекпад) и `ANS0` (внутренний NVMe) вообще не появлялись в дереве PnP (`_DEVICE_NODE`), драйверы `AppleInput.sys` и `AppleAns.sys` даже не загружались.
- **Первопричина:** В `firmware/AsiWinPkg/AcpiTables/DsdtT8112.asl` оставалась старая заглушка прототипа:
  - `_STA` возвращал `0x00` для `AINP` и `ANS0`;
  - `AINP` имел ошибочный `_HID = "APPL0001"` (SPI-HID) и лишь 1 MMIO-регион вместо DockChannel MTP (`APPL0004`, 3 банка `0x24EB14000`, `0x24EB30000`, `0x24EB34000`, IRQ `850`);
  - `ANS0` имел общий `_HID = "APPL0003"` и передавал в `ranges[1]` базу ASC (`0x277400000`) вместо Mailbox (`0x277408000`).
- **Решение:**
  - Обновлён профиль `t8112-8c` в `acpi/src/profiles.c`, перегенерирован `DsdtT8112.asl` через `asi-acpigen`, синхронизирован `AsiWinAcpiDxe/asi_acpi/`, пересобран `ASI_WIN_EFI-t8112-hvc.fd`:
    - `AINP`: `_HID = "APPL0004"`, 3 банка (`0x24EB14000`, `0x24EB30000`, `0x24EB34000` по `0x4000`), IRQ `850`, `_STA = 0x0F`.
    - `ANS0`: `_HID = "APPL8112"`, `_CID = "APPL0003"`, 2 банка (`0x27BCC0000+0x60000`, `0x277408000+0x4000`), IRQ `724`, `_STA = 0x0F`.
- **Защита от регрессии:** Любые правки DSDT делаются строго в `acpi/src/profiles.c` с последующим `make -C acpi test`, копированием в `AsiWinPkg` и пересборкой `build_uefi.sh`.

---

## 7. `AppleInput` `Code 31 / 0xC00000BB`: отказ `WdfTimerCreate` на периодическом passive-таймере

- **Симптом:** `AppleInput.sys` загружался на `ACPI\APPL0004`, но PnP-узел переходил в состояние ошибки **`CM_PROB_FAILED_ADD` (Code 31)** со статусом **`0xC00000BB` (`STATUS_NOT_SUPPORTED`)** внутри `AsiEvtDriverDeviceAdd`.
- **Первопричина:** В KMDF **запрещено** комбинировать периодический таймер (`WDF_TIMER_CONFIG_INIT_PERIODIC`, `Period != 0`) с уровнем исполнения **`WdfExecutionLevelPassive`** — `WdfTimerCreate` на ARM64 Windows 11 немедленно возвращает `STATUS_NOT_SUPPORTED`. Дополнительно, попытка создавать два отдельных `VHFHANDLE` на один и тот же `WDM DeviceObject` конфликтовала с моделью дочерних PDO VHF.
- **Решение (`drivers/apple-input/win/apple_input_kmdf.c`):**
  1. Заменён периодический таймер на **one-shot (`Period == 0`)** с `WdfExecutionLevelPassive`:
     ```c
     WDF_TIMER_CONFIG_INIT(&tcfg, AsiEvtPollTimer);
     tattrs.ExecutionLevel = WdfExecutionLevelPassive;
     status = WdfTimerCreate(&tcfg, &tattrs, &ctx->PollTimer);
     ```
     В конце `AsiEvtPollTimer()` таймер сам перезапускает себя через `WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(8))` пока `ctx->DcPollActive == TRUE`.
  2. Для DockChannel MTP клавиатура, Consumer Control и трекпад объединены в **единый multi-TLC HID-дескриптор (`g_apple_mtp_combo_desc`)** поверх одного `VHFHANDLE` (`Ctx->KeyboardVhf`).
- **Защита от регрессии:** Никогда не использовать `WDF_TIMER_CONFIG_INIT_PERIODIC` с `WdfExecutionLevelPassive`; использовать единый multi-TLC `VHFHANDLE` на один WDFDEVICE.

---

## 8. WinPE `VHF\HID_DEVICE_SYSTEM_VHF` `0xC0000494`: отсутствие `MsHidKmdf.inf` / `mshidkmdf` в `boot.wim`

- **Симптом:** После исправления Code 31 сам драйвер `AppleInput.sys` стартовал чисто (`Problem=0`), VHF создавал виртуальный PDO `VHF\HID_DEVICE_SYSTEM_VHF\...`, но этот дочерний PDO зависал с ошибкой **`0xC0000494` (`STATUS_PNP_FUNCTION_DRIVER_REQUIRED`)**, поэтому `hidclass`/`kbdhid`/`mouhid` не привязывались.
- **Первопричина:** В минимальном образе WinPE (`sources\boot.wim`) драйвер `hidvhf.inf` присутствует, но в реестре ветки `hidvhf.inf_arm64_*\Configurations\vhfdevice.NT` отсутствует зависимость на `MsHidKmdf.inf` / сервис `mshidkmdf` (KMDF HID minidriver pass-through, который является функциональным драйвером для `vhfdevice.NT`).
- **Решение:**
  - При сборке `winram-l4-signed.img` в `sources\boot.wim` (индексы 1 и 2) добавляются файлы `MsHidKmdf.inf` + `mshidkmdf.sys` из полной установки Windows 11 ARM64 и верифицируется привязка `Service = mshidkmdf` для `hidvhf.inf_arm64_*\Configurations\vhfdevice.NT`.
  - В полноценной установленной Windows 11 (`win11-arm64-l4-installed.qcow2` / раздел `WIN11`) `MsHidKmdf.inf` присутствует из коробки.
- **Защита от регрессии:** После пересборки `winram-l4-signed.img` проверять наличие `mshidkmdf.sys` и `MsHidKmdf.inf` в `DriverStore` внутри `boot.wim`.

---

## 9. Трекпад Apple M2/M3/M4: нативный репорт `MTP_REPORT_ID=0x75` vs boot mouse `0x02`

- **Симптом:** При касании трекпада MacBook Air M2 счётчик пакетов DockChannel `DcPacketsRx` рос, но `DcMouseReports` оставался равен `0`, курсор не двигался.
- **Первопричина:** После загрузки прошивки `tpmtfw-j413.bin` трекпад MTP переходит из простого boot-режима (`Report ID 0x02`, 8-байтовая относительная мышь) в нативный мультитач-формат Apple **`MTP_REPORT_ID = 0x75`**:
  - **`38`-байтовый заголовок `tp_header`:** `pay[22] = num_fingers`, `pay[23] = buttons` (bit 0 = физический клик).
  - **`N × 30`-байтовые структуры `tp_finger`** начиная с `pay + 38`:
    - `+1`: `hover_state` (валидный контакт при `3 <= hover <= 5`),
    - `+2`: `contact_type` (`7` = ладонь/отбрасывается),
    - `+4`: `abs_x` (`int16_t`),
    - `+6`: `abs_y` (`int16_t`, ось Y направлена **вверх**, противоположно экрану Windows!),
    - `+18`: `touch_major` (`int16_t`, должен быть `!= 0`).
- **Решение (`drivers/apple-input/win/apple_input_kmdf.c:611-684`):**
  - В `AsiDcHidDrainFifo()` добавлен парсер `pay[0] == 0x75u && sub_len >= 38u`: фильтрует валидные пальцы, вычисляет дельту первичного пальца с масштабированием `/ 8` и инверсией Y (`dx = (cur_x - TpPrevX) / 8`, `dy = (TpPrevY - cur_y) / 8`, clamp `[-127, +127]`), обрабатывает 1-пальцевый клик как ЛКМ (`0x01`) и 2-пальцевый как ПКМ (`0x02`), и отправляет стандартный 8-байтовый HID Mouse репорт (`0x02`) через `VhfReadReportSubmit()`.
- **Защита от регрессии:** Поддерживать оба формата (`0x02` boot mouse и `0x75` native MTP) до полного включения 5-пальцевого PTP TLC.

---

## 10. Встроенная клавиатура: очистка TLC 1 + `AsiKbdVhfWriteReport` и «молчаливое» поле Setup при живом `kbdclass`

- **Симптом:** При нажатии клавиш встроенной клавиатуры M2 на первом экране Windows Setup визуально ничего не вводилось, что создавало ложное впечатление неработающей клавиатуры.
- **Первопричина (две части):**
  1. **Драйверная часть (реальный баг):** в первом варианте дескриптора TLC 1 клавиатуры содержались нестандартные Apple vendor-элементы (`Usage Page 0xFF00` внутри Keyboard TLC), а callback `AsiKbdVhfWriteReport` (установка индикаторов Caps/Num Lock от `kbdhid.sys`) мог возвращать ошибку при расхождении длины буфера, срывая инициализацию индикаторов.
  2. **UI-особенность Windows Setup:** на первом экране Windows Setup (выбор языка/региона) фокус находится на **read-only выпадающем списке** — нажатие обычных букв не печатает текст, хотя сканкоды исправно проходят весь стек!
- **Решение (`drivers/apple-input/win/apple_input_kmdf.c:216-239, 334-368, 555-583`):**
  1. TLC 1 очищен до строгого стандарта **USB HID 1.11 6KRO Boot Keyboard** (9 байт: `Report ID 0x01` + 1B modifiers + 1B reserved + 6B keycodes; `Fn`-ремаппинг Backspace→Delete, стрелки→Home/End/PgUp/PgDn).
  2. `AsiKbdVhfWriteReport` всегда завершается с **`STATUS_SUCCESS`**, чтобы `kbdhid.sys` никогда не прерывал открытие устройства.
  3. Прямым чтением RAM M2 (см. [TESTING_AND_DIAGNOSTICS.md](../docs/TESTING_AND_DIAGNOSTICS.md)) подтверждено: в кольцевом буфере `kbdclass` (`KEYBOARD_INPUT_DATA`) реально регистрируются нажатия и отпускания клавиш **`K` (`0x25`), `R` (`0x13`), `F5` (`0x3F`), `J` (`0x24`)**, а комбинации `Shift+F10` / `Tab` / `Space` / `Enter` управляют Windows Setup.
- **Защита от регрессии:** Проверять клавиатуру в WinPE через `Shift+F10` (открытие `cmd.exe`) или инспекцию `kbdclass` + `ASI_DEVICE_CONTEXT.DcKbd01Count`.

---

## 11. `AppleAns` `Code 10 / 0xC00000C2` (`STATUS_ADAPTER_HARDWARE_ERROR`) — 5 последовательных первопричин

Доведение внутреннего NVMe `AppleAns.sys` до живого запуска на реальном M2 Air потребовало последовательно выявить и устранить **5 независимых дефектов** (диагностированных чтением `g_ans_diag[16]`, `_DEVICE_NODE` и дизассемблированием `storport.sys` прямо из живой RAM M2):

### (a) Отсутствие `Parameters\PnpInterface` и `BusType` в `AppleAns.inf`
- **Причина:** `storport.sys` отклоняет ACPI-минипорты, если в ветке сервиса не перечислены разрешённые типы шин `PnpInterface` и тип шины `BusType`.
- **Фикс (`drivers/apple-ans/win/AppleAns.inf:134-141`):**
  ```ini
  HKR,Parameters\PnpInterface,0,0x00010001,1    ; Internal
  HKR,Parameters\PnpInterface,5,0x00010001,1    ; PCIBus
  HKR,Parameters\PnpInterface,15,0x00010001,1   ; PNPBus (ACPI)
  HKR,Parameters\PnpInterface,17,0x00010001,1   ; ACPIBus
  HKR,Parameters,BusType,0x00010001,0x00000011  ; BusTypeNvme (0x11)
  ```

### (b) Лимит `< 4 GiB` у `StorPortGetUncachedExtension` на Apple Silicon
- **Причина:** `StorPortGetUncachedExtension()` — устаревший 32-битный аллокатор, требующий физическую память ниже `4 GiB` (`0xFFFFFFFF`). На Apple Silicon **100% DRAM находится выше 32 GiB** (`0x880000000+` на M2, `0x10000000000+` на M4 Max), поэтому вызов всегда возвращал `NULL` (`FailStage = 10`).
- **Фикс (`appleans_storport.c:525-542`):** переход на 64-битный **`StorPortAllocateContiguousMemorySpecifyCacheNode()`** с `high_addr = (1ULL << a->Profile->pa_bits) - 1ULL` и `MmCached` (DMA на Apple Silicon кэш-когерентен, `_CCA = 1`).

### (c) Ложный low-IPA алиас `0x8A0100000..0x8E0000000` отклонял identity-память M2
- **Причина:** Старый `profile->default_dma_map` содержал устаревший диапазон low-IPA алиаса `0x8A0100000..0x8E0000000` от ранних прототипов M1, из-за чего `ans_ipa_to_pa()` отвергал абсолютно валидные адреса гостевой RAM M2 (которая маппится 1:1 identity в `0x880000000..0x980000000`).
- **Фикс (`appleans_storport.c:418-436`, `AppleAns.inf`):** по умолчанию включён 1:1 identity DMA-маппинг (`ans_dma_map_init_identity` + `DmaIdentityOnly = 1`), а legacy-алиас включается только при явном `EnableLowIpaAlias = 1`.

### (d) `storport.sys @ 0x6802c..0x680a4`: `StorPortGetDeviceBase` требовал `PNPBus (15)` / `ACPIBus (17)`
- **Причина:** Анализ живого бинарника `storport.sys` по RVA `0x6802c..0x680a4` показал, что `StorPortGetDeviceBase()` немедленно возвращает `NULL`, если `AdapterInterfaceType == InterfaceTypeUndefined` (или не совпадает с типом шины PnP-ресурсов). В результате `sp_map_mmio()` проваливался на первом же BAR (`FailStage = 5`).
- **Фикс (`appleans_storport.c:168-182, 325-327`):**
  - В `DriverEntry`: `init.AdapterInterfaceType = PNPBus;` + `init.FeatureSupport = STOR_FEATURE_SET_ADAPTER_INTERFACE_TYPE | STOR_FEATURE_ADAPTER_NOT_REQUIRE_IO_PORT;`.
  - В `sp_map_mmio()`: каскадный fallback `cfg->AdapterInterfaceType` -> `PNPBus` -> `Internal`.

### (e) 16 KiB выравнивание очередей считалось по VA вместо PA (падение в 75% загрузок!)
- **Причина:** Очереди Apple ANS2 и таблицы NVMMU TCB аппаратно требуют **16 KiB (14-битного) физического выравнивания** (`ANS_QUEUE_ALIGN = 0x4000`). В Windows ARM64 размер страницы — **4 KiB (12 бит)**, поэтому виртуальный адрес (VA) и физический адрес (PA) совпадают только в младших 12 битах! Выравнивание `CommonBuffer` по VA давало 16 KiB-выровненный PA лишь с вероятностью **25%**, а в **75% загрузок** падало на проверке `(q_pa[i] & 0x3FFF) != 0` (`FailStage = 11`).
- **Фикс (`appleans_storport.c:544-558`):**
  ```c
  STOR_PHYSICAL_ADDRESS base_ipa = StorPortGetPhysicalAddress(a, NULL, a->CommonBuffer, &base_contig);
  ULONGLONG pa_mis = (ULONGLONG)base_ipa.QuadPart & (ANS_QUEUE_ALIGN - 1ULL);
  ULONG_PTR pa_pad = pa_mis ? (ULONG_PTR)(ANS_QUEUE_ALIGN - pa_mis) : 0u;
  ULONG_PTR aligned = (ULONG_PTR)a->CommonBuffer + pa_pad;
  ```
  Теперь `q_pa[0..5]` гарантированно 16 KiB-выровнены в **100% загрузок**.

- **Защита от регрессии:** Контроль `g_ans_diag[7] == 0` (`FindAdapter` OK), `g_ans_diag[12] == 0` (`Initialize` OK), `g_ans_diag[13] == 0xDE71CE55` и `g_ans_diag[15] > 0` (количество LBA Namespace 1).

---

## 12. Дополнительные критические фиксы EL2-стабильности (WFI, PMU, FIQ, DART)

| Коммит | Проблема | Причина и фикс |
|---|---|---|
| `505d882` | `BugCheck 0xA` в `HalProcessorIdle` / `KfRaiseIrql` на M2 | Глубокий `WFI` обнулял `x0..x18`. Включён `CYC_OVRD_WFI_MODE(2)` на всех ядрах M2; для M4 Max добавлен fallback `HCR_EL2.TWI` -> `WFE` (`d23b062`). |
| `113db5e` | `EC=0x3F` / `BugCheck 0xA` при старте ядра Windows | Нестандартный Apple PMU экспонировался в `ID_AA64DFR0_EL1`. Занулён `PMUVer=0` + перехват `HACR_EL2[56]`. |
| `d23b062` | Потерянные SGI (`BugCheck 0x101`), задержка таймеров вторичных ядер до 1 с, порча стека на warm reboot | Lock-free FIQ fast path (очистка `IPI_SR_PENDING` **до** drain), `VM_TMR_FIQ_ENA_EL2` на вторичных ядрах, `if (read_sctlr() & SCTLR_M) return;` в `mmu_secondary_setup()`, `CNTVOFF_EL2 = 0`, атомарные битовые маски `vGICv3`, охрана M4 sysregs. |
| `3eedfb5` | `hv_win_pcie` не пропускал `dart-apcie0` на M2 | `dart-apcie0` тактируется от родителя и не имеет собственного `clock-gates`; разрешён parent-clocked DART + проверка реальной маски SID (`ENABLE_STREAMS`). |
