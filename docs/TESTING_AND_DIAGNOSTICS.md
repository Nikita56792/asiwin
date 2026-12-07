# Верификация, тестирование и живая диагностика (`TESTING_AND_DIAGNOSTICS`)

Полное инженерное руководство по регрессионной верификации (`check_stack.py` — 27/27 гейтов), эмуляторным стендам QEMU/Watari/SPTM и неразрушающей живой диагностике ядра Windows 11 ARM64 в RAM реального MacBook Air M2 по USB-C (`m1n1` proxy).

---

## 1. Мастер-набор регрессионных проверок (`tools/check_stack.py` — 27/27 гейтов)

Запуск всех 27 автоматических проверок (Tier 1 хост + Tier 2 QEMU) с сохранением структурированного отчёта `/Volumes/w11-dev/runs/stack-check-<timestamp>/result.json`:
```bash
source tools/env.sh
.venv/bin/python tools/check_stack.py
```

### Полный список 27 гейтов (последний прогон `stack-check-20261203-111050`: **27/27 PASS**)

| # | Имя гейта в `check_stack.py` | Уровень | Что проверяется |
|---:|---|---|---|
| 1 | `tier1_watariboot_acpigen` | Tier 1 | Референсный генератор ACPI `WatariBoot` |
| 2 | `tier1_watariboot_el2_host` | Tier 1 | Хост-тесты EL2 `WatariBoot` |
| 3 | `tier1_siliconcamp_vgic_static` | Tier 1 | Статический чекер vGICv3 `SiliconCamp` |
| 4 | `tier1_siliconcamp_selftest_static` | Tier 1 | Статический чекер `AppleVgicSelfTestDxe` |
| 5 | `tier2a_qemu_gicv3_oracle` | Tier 2A | Stock QEMU 11.0.3 QTest GICv3 oracle (**26/26 проб**) |
| 6 | `tier2a_qemu_el2_boot` | Tier 2A | Загрузка EL2 в Stock QEMU (`tcg-el2`) |
| 7 | `tier2a_qemu_el2_vgic_traps` | Tier 2A | Перехват и эмуляция vGICv3 в Stock QEMU |
| 8 | `phase1_hardware_iodt_validate` | Tier 1 | Валидация `IODeviceTree` `Mac16,5` (**830/830** регионов, 0 PII) |
| 9 | `phase1_dynamic_acpi_7_socs` | Tier 1 | Динамический `asi-acpigen` для **7/7 SoC** (**1 086 C-проверок** + `iasl -d`) |
| 10 | `phase2_unified_m1n1_el2_host` | Tier 1 | Хост unit-тесты `unified-m1n1-win` (**12/12 сьютов, 8 678 проверок**) |
| 11 | `phase2_asiboot0_verify` | Tier 1 | CRC-32 + SHA-256 верификация автономного `asiwin-t6041-boot.bin` |
| 12 | `phase2_driver_apple_ans` | Tier 1 | Тесты `AppleAns` (ASan/UBSan, **8 087 проверок**) |
| 13 | `phase2_driver_apple_input` | Tier 1 | Тесты `AppleInput` SPI-HID + DockChannel MTP + PTP (**7/7 сьютов**) |
| 14 | `phase2_driver_apple_agx_2d_3d` | Tier 1 | Тесты `AppleAgx` 2D/3D/UAT/NEON 10-bit/DirectFlip (**9/9 сьютов**) |
| 15 | `phase3_driver_apple_wlan_bt` | Tier 1 | Тесты `AppleWlanBt` MsgBuf/TRX/BT HCI (**4/4 сьюта**) |
| 16 | `phase3_driver_apple_audio_dsp` | Tier 1 | Тесты `AppleAudio` MCA/ADMAC + Q31 Speaker DSP (**8/8 сьютов**) |
| 17 | `phase3_driver_apple_power` | Tier 1 | Тесты `ApplePower` PEP/SMC/Fan PID/UCM PD (**4/4 сьюта**) |
| 18 | `phase2_wdk_pe32_arm64_probe` | Tier 1 | Валидация PE32+ ARM64 (`0xAA64`) драйверного тулчейна |
| 19 | `phase3_macos_pe32_6_drivers` | Tier 1 | Кросс-сборка 6/6 `.sys` PE32+ на macOS (`build_drivers_macos.py`) |
| 20 | `phase3_wdk_parallels_check` | Tier 1 | Read-only проверка Parallels VM + `AsiWinDrivers.sln` (7/7 проверок) |
| 21 | `phase3_bringup_tether_tests` | Tier 1 | Unit-тесты `asiwin_tether.py` (`pytest`, **15/15 PASS**, защита от `m1n1.setup`) |
| 22 | `phase3_bringup_preflight` | Tier 1 | Проверка всех артефактов и 32 MiB планов памяти (`preflight READY`) |
| 23 | `tier2b_qemu_watari_aic_boot` | Tier 2B | `qemu-watari` 11.1.2 загрузка M1 `run-m1-6.sh` (`AICv1` + `0x800000000`) |
| 24 | `phase1_qemu_m4max_aic3_1tb` | Tier 2B | QTest M4 Max (**5/5**: `AICv3` + 1 TB `0x10000000000` + 32 CPU) |
| 25 | `phase2_el2_chain_t6041_highram` | Tier 2B | Цепочка EL2 -> `AsiWinPkg` на high-RAM `watari-aic` (`w11_bench.py`) |
| 26 | `phase2_edk2_16c_acpi_vgic_win11` | Tier 2B | 16-ядерный `tcg-el2` -> `[ASIWIN-ACPI]` -> `[VGIC-SELFTEST] PASS` -> `bootmgfw.efi` |
| 27 | `tier2b_qemu_sptm_aic_v1_v2_qtest` | Tier 2B | `qemu-sptm` `apple-aic-test` (**15/15 qtests** для AICv1 и AICv2) |

---

## 2. Изолированные стенды QEMU / Watari / SPTM

Для быстрой отладки изменений в UEFI/ACPI/драйверах без перезагрузки Mac используется раннер [tools/launch_w11_qemu.py](../tools/launch_w11_qemu.py) (создаёт временные APFS CoW-снапшоты, запускает `swtpm`, защищает процесс через `caffeinate -i -d`, отслеживает serial-маркеры и детектирует BSOD/PANIC):

```bash
# 1. Быстрая проверка установленной Windows 11 Pro ARM64 (HVF 8 vCPU, -snapshot, ~40 с до рабочего стола)
.venv/bin/python tools/launch_w11_qemu.py \
  --mode hvf --smp 8 --memory 4G \
  --disk /Volumes/w11-dev/images/win11-arm64-l4-installed.qcow2 \
  --label hvf-desktop-check

# 2. Полная эмуляция EL2 (TCG, 16 ядер, AsiWinPkg + Dynamic ACPI + vGIC 53/53) + GDB на :1234
.venv/bin/python tools/launch_w11_qemu.py \
  --mode tcg-el2 --smp 16 --memory 2G \
  --kernel /Volumes/w11-dev/edk2/out/ASI_WIN_EFI-qemu_virt-pl011.fd \
  --disk /Volumes/w11-dev/images/winram-l4-signed.img \
  --marker "[VGIC-SELFTEST] PASS" --marker "Loading files..." --timeout 45
```

---

## 3. Быстрый read-only сканер RAM M2: 12-инструкционный ARM64-стаб (`0.05 с` на 4 GiB)

Чтение 4 GiB гостевой RAM (`0x880000000..0x980000000`) по USB-C через `iface.readmem()` занимает минуты. Для мгновенного поиска структур ядра Windows (`"ANSD"`, `'pIsA'`, `'Dnod'`, заголовков `MZ`/`PE`, строк `AppleAns`/`AppleInput`) прямо на M2 в EL2 запускается компактный **12-инструкционный read-only ARM64-стаб** (собирается `aarch64-elf-as`, грузится в буфер `u.malloc()` и вызывается через `p.call()`):

- **Скорость:** сканирование всех **4 GiB RAM за `~0.05 с`** (`~80 ГБ/с` — аппаратная полоса LPDDR5 M2!).
- **Безопасность:** строго read-only по гостевой RAM (пишет только совпавшие адреса в выделенный `u.malloc()` буфер результатов), не трогает диски/NVRAM/PMU.

```asm
// 12-инструкционный ARM64 сканер 32-битного маркера (например, "ANSD"=0x414E5344 или "Dnod"=0x646F6E44)
// x0 = start_pa (например, 0x880000000)
// x1 = end_pa   (например, 0x980000000)
// x2 = target_u32 (32-битная сигнатура)
// x3 = out_buf  (массив u64 для адресов совпадений)
// x4 = max_hits (лимит записей в out_buf)
// Возвращает в x0: число найденных совпадений
.global _start
_start:
    mov     x5, #0              // 1. hit_count = 0
1:
    ldr     w6, [x0], #4        // 2. прочитать 32-битное слово и сдвинуть x0 += 4
    cmp     w6, w2              // 3. сравнить с target_u32
    b.ne    2f                  // 4. если не совпало -> следующий адрес
    cmp     x5, x4              // 5. проверка лимита out_buf
    b.hs    2f                  // 6. если буфер полон -> не писать
    sub     x7, x0, #4          // 7. восстановить точный PA совпадения
    str     x7, [x3, x5, lsl #3]// 8. сохранить PA в out_buf[hit_count]
    add     x5, x5, #1          // 9. hit_count++
2:
    cmp     x0, x1              // 10. достигли end_pa?
    b.lo    1b                  // 11. цикл
    mov     x0, x5              // 12. return hit_count
    ret
```

*(Вариант с шагом `#16` или проверкой 64-битной сигнатуры собирается аналогично; после `p.call(stub_addr, 0x880000000, 0x980000000, tag, out_buf, 64)` хост считывает только `hit_count * 8` байт из `out_buf` и адресно читает найденные структуры!)*

---

## 4. Чтение живых диагностических структур ядра Windows

После того как сканер нашёл физический адрес структуры в RAM M2 (приостановив гостя через proxy или в момент живой инспекции), каждая подсистема декодируется за доли секунды без подключения WinDbg:

### 4.1 Телеметрия `AppleAns`: массив `g_ans_diag[16]` (сигнатура `"ANSD"` = `0x414E5344`)
Определён в [appleans_storport.c:17](../drivers/apple-ans/win/appleans_storport.c#L17). Расшифровка всех 16 слов `ULONG`:

| Индекс | Поле / Назначение | Ожидаемое здоровое значение (M2) |
|---:|---|---|
| `[0]` | Магический маркер | `0x414E5344` (`"ANSD"`) |
| `[1]` | Счётчик вызовов `DriverEntry` | `1` |
| `[2]` | Возврат `StorPortInitialize()` | `0x00000000` (`STATUS_SUCCESS`) |
| `[3]` | Счётчик вызовов `AppleAnsFindAdapter` | `1` |
| `[4]` | `ConfigInfo->AdapterInterfaceType` | `15` (`PNPBus`) или `17` (`ACPIBus`) |
| `[5]` | `ConfigInfo->NumberOfAccessRanges` (сырое от StorPort) | `5` (`APPLE_ANS_MAX_ACCESS_RANGES`) |
| `[6]` | `n_ranges` (реально заполненные BAR из ACPI `_CRS`) | `2` (M2) или `4` (M4 Max) |
| `[7]` | Код ошибки `FindAdapter` (`FailStage`) | **`0` = PASS** (`5`=map BAR fail, `10`=alloc fail, `11..16`=PA align/span fail, `20..23`=PRP/Identify/init fail) |
| `[8]` | Статус `StorPortAllocateContiguousMemorySpecifyCacheNode` | `0x00000000` (`STOR_STATUS_SUCCESS`) |
| `[9..10]` | `q_pa[0]` (Admin SQ physical addr lo32 / hi32) | 16 KiB-выровненный PA (`(q_pa[0] & 0x3FFF) == 0`, `hi32 == 0x8` или `0x9`) |
| `[11]` | Счётчик вызовов `AppleAnsInitialize` | `1` |
| `[12]` | Код ошибки `Initialize` | **`0` = PASS** (`2`=RTKit attach, `6`=no ASC/SART, `7`=NVMe enable, `8/9`=Identify Ctrl/NS, `11`=Create IOQ) |
| `[13]` | `ANS_NVME_BOOT_STATUS` (`nvme + 0x1300`) | **`0xDE71CE55`** (`ANS_NVME_BOOT_STATUS_OK`) |
| `[14]` | Статус `ans_nvme_enable()` | `0` (`ANS_NVME_OK`) |
| `[15]` | При `[12]==0`: число LBA Namespace 1 (lo32); иначе код ошибки `id_st` | `> 0` (реальный объём NVMe) |

### 4.2 Телеметрия `AppleInput`: структура `ASI_DEVICE_CONTEXT` (pool tag `'pIsA'`)
Определена в [apple_input_kmdf.h:37-98](../drivers/apple-input/win/apple_input_kmdf.h#L37-L98). Поиск по pool tag `'pIsA'` (`0x41734970` в заголовке пула KMDF) или по последовательности `Mmio[0..2].PhysBase` (`0x24EB14000`, `0x24EB30000`, `0x24EB34000`) позволяет мгновенно проверить живые счётчики:
- `TransportKind`: `ASI_TRANSPORT_DOCKCHANNEL_MTP` (`APPL0004`), `MmioCount == 3`.
- `KeyboardRunning == 1`, `MouseRunning == 1`, `DcPollActive == 1`.
- `DcPacketsRx`: растёт при любом касании клавиатуры или трекпада (подтверждает работу DockChannel FIFO + checksum `0xFFFFFFFF`).
- `DcKbdReports` / `DcKbd01Count` / `DcKbd52Count` / `LastKbdVhfStatus` (должно быть `0` = `STATUS_SUCCESS`) / `LastKbdRaw[16]` (последний сырой HID-пакет клавиши).
- `KbdWriteReportCount` / `LastKbdWriteLen`: подтверждает, что `kbdhid.sys` открыл клавиатуру и прислал LED output report.
- `DcMouseReports` / `TpHavePrev` / `TpPrevX` / `TpPrevY` / `TpPrevButtons`: живые координаты и клики трекпада `0x75`.

### 4.3 Инспекция PnP-узлов Windows: `_DEVICE_NODE` (pool tag `'Dnod'`)
Для диагностики ошибок PnP (Code 10, Code 31, `0xC0000494`) без WinDbg сканируется RAM по pool tag **`Dnod`** (`0x646F6E44`):
- В каждом `_DEVICE_NODE` проверяются:
  - `InstancePath` (UTF-16 строка, например `ACPI\APPL8112\0`, `ACPI\APPL0004\0`, `VHF\HID_DEVICE_SYSTEM_VHF\...`),
  - `ServiceName` (`AppleAns`, `AppleInput`, `mshidkmdf`, `USBXHCI`),
  - `State` (`DeviceNodeStarted = 0x308`),
  - `Problem` (`0` = устройство работает; `10` = `CM_PROB_FAILED_START`; `31` = `CM_PROB_FAILED_ADD`),
  - `ProblemStatus` (точный `NTSTATUS`, например `0xC00000C2`, `0xC00000BB`, `0xC0000494`).

### 4.4 Проверка кольцевого буфера `kbdclass` (`KEYBOARD_INPUT_DATA`)
Чтобы отделить проблему драйвера от read-only поля в UI Windows Setup, инспектируется структура расширения `kbdclass.sys` (`InputData` ring buffer из 12-байтовых записей `KEYBOARD_INPUT_DATA { USHORT UnitId, MakeCode, Flags, Reserved; ULONG ExtraInformation; }`):
- При нажатии и отпускании реальных клавиш на встроенной клавиатуре M2 в буфере появляются пары `Make` (`Flags=0`) / `Break` (`Flags=1`) со стандартными PS/2 Set-1 `MakeCode`: например `K` (`0x25`), `R` (`0x13`), `F5` (`0x3F`), `J` (`0x24`), `LShift` (`0x2A`), `F10` (`0x44`).

---

## 5. Живая инспекция регистров и 30-битные скриншоты (`m2_win_inspect.py`)

Скрипт [bringup/m2_win_inspect.py](../bringup/m2_win_inspect.py) (строго read-only, запрещает `m1n1.setup`/`m1n1.hw.pmu`) в одну команду:
1. Читает ключевые системные регистры EL2/EL1 (`ELR_EL2`, `SPSR_EL2`, `ESR_EL2`, `FAR_EL2`, `HCR_EL2`, `SCTLR_EL12`, `TTBR0/1_EL12`, `VBAR_EL12`, `SP_EL1`, `TPIDR_EL1`).
2. Транслирует `ELR_EL2` через `p.hv_translate()` и дизассемблирует ±32 байта через `capstone`.
3. Находит базовый `MZ`/`PE` образ (например `ntoskrnl.exe` или `storport.sys`) и вычисляет точный `RVA = ELR - base`.
4. Просматривает 4 KiB стека `SP_EL1` на наличие 19 известных кодов BugCheck (`0x1E`, `0x50`, `0x7B`, `0xA5`, `0x101`, `0x116`, `0x133`, `0x139`, `0xC000021A` и др.).
5. Снимает аппаратный скриншот экрана MacBook Air M2 (`2560×1664`, downscale 2× -> `1280×832` PNG):
   - **Режим `--hw30` (реальный 30-битный буфер DCP `0xBE18B0000`):** декодирует `x2r10g10b10` по формуле `r = (px >> 22) & 0xFF`, `g = (px >> 12) & 0xFF`, `b = (px >> 2) & 0xFF` — показывает **именно ту картинку, которую видит глаз на экране Retina**.
   - **Режим без `--hw30` (shadow-буфер `0xBD0000000`):** декодирует 8-битный `BGRX8` напрямую из буфера Windows.

```bash
# Снять реальный 30-битный аппаратный скриншот с экрана M2 Air + дамп регистров и BugCheck-проверку:
.venv/bin/python bringup/m2_win_inspect.py \
  --hw30 --fb-addr 0xbe18b0000 \
  --fb-out /Volumes/w11-dev/runs/m2_hw30_live.png

# Только регистры/стек без чтения 16 MiB framebuffer (мгновенно):
.venv/bin/python bringup/m2_win_inspect.py --no-fb
```
