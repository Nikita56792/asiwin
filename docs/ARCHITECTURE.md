# Сквозная архитектура стека Windows 11 ARM64 на Apple Silicon

## 1. Почему необходим тонкий слой EL2 (Thin Hypervisor)

Немодифицированное ядро **Windows 11 ARM64** (`ntoskrnl.exe` + `hal.dll`) предъявляет жёсткие архитектурные требования, которые аппаратно отсутствуют на Apple Silicon (`M1`–`M4`):
1. **Контроллер прерываний ARM GICv3 в MADT:** `hal.dll` жёстко требует `GICD`/`GICR` и модель **lazy-IRQL** с аппаратным `ICC_PMR_EL1` / running-priority preemption. В контроллерах Apple **AICv1 / AICv2 / AICv3** нет аппаратного маскирования по приоритету и нет GICv3-регистров, а интерфейс расширений HAL (`halext`) закрыт под NDA Microsoft.
2. **Таймеры Apple FIQ:** таймеры ARM Generic Timer на Apple Silicon приходят в **EL2 FIQ** (через `VM_TMR_FIQ_ENA_EL2`), а не как стандартные GIC PPI `27`/`30`.
3. **Разделение 4 KiB CPU и 16 KiB GPU UAT / DART:** ядра Apple Silicon аппаратно поддерживают **4 KiB страницы в EL1/EL0** (`ID_AA64MMFR0_EL1.TGran4`), поэтому Windows работает нативно без патчей ядра. Но GPU UAT и DART работают на **16 KiB страницах**, а совместное использование `VMID=0` сбрасывает TLB GPU при каждой CPU-инвалидации.
4. **Специфика WFI / PMU / 30-битного DCP:** на M2 глубокий `WFI` при `CYC_OVRD_WFI_MODE=0` обнуляет `x0..x18`; нестандартный Apple PMU вызывает `EC=0x3F` в Windows; встроенный дисплей DCP требует 30-битного формата `x2r10g10b10` вместо 8-битного `BGRX8`.

Поэтому используется **минимальный EL2-гипервизор (`unified-m1n1-win`)**: нулевая эмуляция CPU, нулевая эмуляция GPU/NVMe/USB/MTP-данных — EL2 перехватывает только системные регистры GICv3/PSCI/PMU/UAT и безопасно пробрасывает реальное MMIO в Stage-2.

```mermaid
flowchart TB
    subgraph HW["Аппаратный уровень Apple Silicon (M2 T8112 / M4 Max T6041)"]
        CPU["ARMv8.5/9.2 CPU<br/>EL1/EL0 4 KiB native"]
        AIC["Apple AICv2 / AICv3<br/>+ Fast IPI + FIQ Timers"]
        FB["DCP 30-bit Display<br/>x2r10g10b10"]
        ANS["ANS2 NVMe + SARTv3/v4<br/>+ RTKit v12 IOP"]
        MTP["DockChannel MTP + SMC<br/>+ DART-MTP + tpmtfw"]
        USB["DWC3 USB-C Port 1 (Host)<br/>+ Port 0 (m1n1 Tether)"]
        PCIE["APCIE + DART-APCIE0<br/>(BCM4387/4388 WLAN/BT)"]
        GPU["AGX GPU G14G / G16X<br/>16 KiB UAT (VMID=0)"]
    end

    subgraph EL2["EL2 Thin Hypervisor: unified-m1n1-win (branch win11-multi-soc @ d108569)"]
        VGIC["hv_win_vgic + hv_win_msi<br/>Lock-free FIQ, SPI 512..703 MSI,<br/>704..713 fixed platform"]
        PSCI["hv_win_psci<br/>Multi-cluster SMP, CYC_OVRD / TWI-WFE,<br/>PSCI_CPU_SUSPEND & PSCI_SYSTEM_SUSPEND (S0ix)"]
        VMID["hv_win_vmid<br/>Stage-2 VMID=1 vs UAT VMID=0"]
        BLIT["hv_win_fb_shadow (0xc15)<br/>BGRX8 -> x2r10g10b10 @ 60 Hz"]
        HANDOFF["Bare-Metal Handoff<br/>hv_win_ans (f&4) | hv_win_mtp (f&8, 0xc16)<br/>hv_win_xhci (f&2) | hv_win_pcie (f&1) | hv_win_tpm (f&32)"]
    end

    subgraph UEFI["EL1 UEFI: EDK2 AsiWinPkg + Dynamic ACPI (asi-acpigen)"]
        ACPI["AsiWinAcpiDxe (7 SoCs)<br/>MADT, PPTT, GTDT, FADT (S0ix), TPM2, MCFG, DBG2,<br/>DSDT (_LPI, ATC0/ATC1, CAM0, AGX0)"]
        TESTS["AppleVgicSelfTestDxe (53/53)<br/>AsiWinSmbiosDxe (UUIDv5) | AsiWinSimpleFbDxe | AsiWinRamDiskDxe"]
    end

    subgraph WIN["EL1/EL0: Stock Windows 11 ARM64 + 7 WDK-драйверов + Vulkan ICD мост"]
        NT["bootmgfw.efi -> winload.efi -> ntoskrnl.exe / hal.dll"]
        D1["AppleAns.sys (StorPort)"]
        D2["AppleInput.sys (KMDF + VHF)"]
        D3["AppleAgx.sys 1.0.0.3 (WDDM KMDOD + Ext Target #1 + ASI_AGX_OP_*)"]
        VK["apple-agx-vk (Honeykrisp Vulkan ICD + DXVK/vkd3d-proton)"]
        D4["AppleAudio.sys (ACX + Q31 DSP)"]
        D5["ApplePower.sys 1.0.0.3 (PEP/SMC/UCM/ATC-PHY)"]
        D6["AppleWlanBt.sys (WiFiCx + BT)"]
        D7["AppleCamera.sys 1.0.0.1 (ISP + 4-slot queue + KSCATEGORY_VIDEO_CAMERA)"]
        INBOX["Inbox USBXHCI.SYS & pci.sys"]
    end

    HW <--> EL2
    EL2 --> UEFI
    UEFI --> WIN
    VK -.->|"DxgkDdiEscape (10 opcodes)"| D3
    D1 -.-> ANS
    D2 -.-> MTP
    D3 -.-> GPU
    INBOX -.-> USB
    INBOX -.-> PCIE
```

---

## 2. EL2-гипервизор (`unified-m1n1-win`)

Исходное дерево: `/Volumes/w11-dev/m1n1/unified-m1n1-win` (ветка `win11-multi-soc`, HEAD `d108569`), регрессионный хост-набор: [hypervisor/tests/test_hv_win.c](../hypervisor/tests/test_hv_win.c) (**12/12 наборов, 8 678 проверок**), аудит: [reliability_audit_l4_m4.md](../hypervisor/reliability_audit_l4_m4.md).

### 2.1 `hv_win_vgic` и `hv_win_msi` (Виртуальный GICv3 и маршрутизация AIC2/AIC3)
- **Схема инжекции прерываний:** `VENG1=0` + программная эмуляция `ICC_*_EL1` с прямым управлением `HCR_EL2.VI` (`hw_set_vi()` + `isb`), байтовым доступом к `IPRIORITYR` и точной моделью `running_priority` / `ICC_PMR_EL1` preemption.
- **Lock-free Windows FIQ fast path (`d23b062`):** в `hv_exc_fiq()` очистка `SYS_IMP_APL_IPI_SR_EL1` (`IPI_SR_PENDING`) + `dsb ish` + `isb` выполняется строго **до** вычитывания очередей SGI/SPI; устранена сериализация всех ядер через глобальный `bhl` спинлок; на каждом вторичном ядре при старте включается `VM_TMR_FIQ_ENA_EL2` (`ENA_P | ENA_V`) и сбрасывается `CNTHCTL_EL1PTEN`.
- **Атомарность и кросс-ядерная доставка:** все операции над `dist.active/enable/pending` и `redist[].active0/enable0/pending0` атомарны (`__atomic_or_fetch` / `__atomic_and_fetch`); `hv_win_vgic_deliver_aic_irq()` маршрутизирует SPI по `GICD_IROUTER` на целевое ядро через IPI.
- **Детерминированное разбиение SPI без коллизий (AIC2/AIC3 > 1019 -> GICv3 SPI):**

| Гостевой SPI (GSIV) | Назначение | M2 (`T8112` AIC2) | M4 Max (`T6041` AIC3) |
|---|---|---|---|
| `512 .. 703` (192) | PCIe GICv2m MSI Frame (`MADT`) | `apcie` `793..824` (32) | `apcie0` `2071..2102` (32) |
| `704 .. 707` (4) | `XHC1` (`usb-drd1`, Порт 1) | `1112 .. 1115` | `1651 .. 1654` |
| `708 .. 711` (4) | `XHC2` (`usb-drd2`, Порт 2) | — | `1683 .. 1686` |
| `712` (1) | `ANS0` (ANS2 NVMe при `IRQ > 1019`) | 1:1 `724` | `2583` -> `712` |
| `713` (1) | `COM0` (`uart0` при `IRQ > 1019`) | 1:1 `739` | `1559` -> `713` |

### 2.2 `hv_win_psci` и управление ядрами CPU
- Поддерживает многокластерные топологии: M2 (`4E+4P`, `MPIDR 0..3`, `0x10100..0x10103`) и M4 Max (`4E+6P+6P`, `MPIDR 0..3`, `0x10100..0x10105`, `0x10200..0x10205`).
- **Удержание состояния при WFI (`505d882`, `d23b062`):** на M2 на всех ядрах выставляется `CYC_OVRD_WFI_MODE(2)`. На M4 Max, где `apple_sysregs_unlocked == false`, выполняется `exc_guard`-зонд и при блокировке активируется `HCR_EL2.TWI` с перехватом гостевого `WFI` и безопасным `WFE` в EL2.
- **Фундамент Modern Standby S0ix (Wave 3):** в `hv_win_psci.c` добавлены обработчики **`PSCI_CPU_SUSPEND`** и **`PSCI_SYSTEM_SUSPEND`**, согласованные с флагом ACPI FADT **`LOW_POWER_S0_IDLE_CAPABLE`** и состояниями **`_LPI`** (проверено хост-тестами; полный цикл quiesce/resume всех RTKit IOP ждёт живой проверки на M2 Air).
- **Синхронизация времени:** `hv_set_time_stealing(false, true)` + `CNTVOFF_EL2 = 0` на всех ядрах исключают дрейф `KeQueryPerformanceCounter`.
- **Чистый рестарт вторичных ядер:** в `mmu_secondary_setup()` добавлена защита `if (read_sctlr() & SCTLR_M) return;` + `ic iallu` перед входом в EL1.
- **Маскирование неподдерживаемых расширений:** `ID_AA64DFR0_EL1.PMUVer = 0` (`113db5e`) предотвращает `EC=0x3F`, `HACR_EL2[56]` перехватывает PMU, динамический `PMCCNTR_EL0` масштабируется под 24 МГц (M1/M2) и 1 ГГц (M3/M4), а `SME`/`MTE` маскируются в `ID_AA64PFR1_EL1`.

### 2.3 Изоляция `VMID=1` (Windows) vs `VMID=0` (GPU UAT) (`hv_win_vmid.c`)
- Windows Stage-2 таблицы страниц (`VTTBR_EL2`) работают с **`VMID = 1`**, а аппаратный транслятор GPU AGX **UAT** использует **`VMID = 0`**.
- Это полностью исключает сброс TLB GPU при каждой CPU-инвалидации Windows (убирает ~9× деградацию 3D-производительности).
- Когда драйвер `AppleAgx.sys` просит сбросить записи UAT, он вызывает EL2 HVC-брокер (`uat_tlbi_enter_vmid0`), который выполняет `dsb oshst` (Outer Shareable барьер для GPU-walker), временно переключает `VMID=0`, исполняет `TLBI ASIDE1OS / VAE1OS / VMALLE1OS` и возвращает `VMID=1`.

### 2.4 30-битный Shadow-блиттер дисплея (`P_HV_WIN_FB_SHADOW = 0xc15`, `5c703a7`)
- Windows `bootmgfw.efi`, `winload.efi` и `Microsoft Basic Display Driver` пишут в framebuffer в 8-битном формате **`BGRX8`**, тогда как Apple Retina / Liquid Retina панели (M1–M4) сканируют 30-битный **`x2r10g10b10`**.
- При `depth & 0xFF == 30` загрузчик `m2_live_l2.py` выделяет 16 MiB shadow-буфер в DRAM (`0xBD0000000`, `Normal-NC / WC`) и передаёт его в EL2 командой `0xc15`:
  ```text
  P_HV_WIN_FB_SHADOW (0xc15): shadow_pa=0xBD0000000, hw_fb_pa=0xBE18B0000, w=2560, h=1664, stride=10240
  ```
- На каждом 1 мс тике EL2 сканирует 128 строк с 64-битным dirty-хешированием `row_hash[y]` и конвертирует только изменённые строки через `bgrx8_to_x2r10g10b10()` (`(r<<2)|(r>>6)`), обеспечивая `60–77 FPS` с `<0.1 мс` оверхеда.
- Перед входом в EL1 вызывается `iodev_set_usage(IODEV_FB, 0)`, чтобы консоль `m1n1` не портила экран Windows.

### 2.5 Bare-Metal Handoff контроллеров (`P_HV_WIN_INIT = 0xc14`)

Флаги битовой маски `flags` в `P_HV_WIN_INIT (0xc14)`:
- **`flags & 1` — PCIe/DART/MSI (`hv_win_pcie.c`):** запускает `pcie_init()`, включает PMGR только для активных корневых `dart-apcie<N>` (исключая неподключённые Thunderbolt `dart-apciec*`, и поддерживая parent-clocked `dart-apcie0` без собственных clock-gates — `3eedfb5`), переводит реализованные SID в bypass (с проверкой `ENABLE_STREAMS` под `exc_guard`), маппит ECAM и MMIO32/64 в Stage-2. При `flags & 1 == 0` ставятся безопасные RAM-only заглушки (all-`0xFF` ECAM, TX-ready UART0, MSI stub).
- **`flags & 2` — USB-C Порт 1 xHCI (`hv_win_xhci.c`):** отвязывает `IODEV_USB1` от консоли `m1n1`, сохраняя Порт 0 через `skip_mask`, подаёт питание PMGR строго по иерархии `atc-phy1 -> dart-usb1 -> usb-drd1`, переключает PHY и DWC3 из Device в **xHCI Host** (`PRTCAPDIR = 1`), переводит оба `dart-usb1` (`16/16` SID) в bypass, маппит `0x502280000` (`0x14000`, `Device-nGnRE`) и привязывает `AIC2 1112..1115 -> SPI 704..707`. При выходе гостя `hv_win_xhci_quiesce()` (`7cc8184`) останавливает DMA (`USBCMD.RS=0`).
- **`flags & 4` — ANS2 NVMe (`hv_win_ans.c`, `f60d465`):** определяет unified vs split-BAR (`nvme-secure-bar`), запускает `asc_init("/arm-io/ans")` + `sart_init("/arm-io/sart-ans")` + `rtkit_boot("ans-win")`, дожидается `NVME_BOOT_STATUS == 0xDE71CE55`, открывает **SART allow-region на всю гостевую RAM** (`sart_add_allowed_region`), чисто останавливает NVMe (`CSTS.RDY=0` при живом RTKit), маппит NVMe (+ NVMMU) и ASC/Mailbox в Stage-2, и привязывает IRQ (`724` 1:1 на M2; `2583 -> SPI 712` на M4 Max). На `P_REBOOT` вызывается `hv_win_ans_quiesce()` (`NVME_CC_SHN_NORMAL` -> `rtkit_sleep` -> `pmgr_reset ANS/ANS2`).
- **`flags & 8` — DockChannel MTP + SMC + `tpmtfw` (`hv_win_mtp.c`, `f60d465`, `1987c4a`, `dababe7`, `d108569`):**
  1. До вызова `0xc14` хост загружает прошивку трекпада `tpmtfw-j413.bin` (`79 110 B`) в RAM по адресу `0xBD2000000` и регистрирует её через **`P_HV_WIN_MTP_FW (0xc16)`**.
  2. `hv_win_mtp_init()` инициализирует `dart-mtp` (`sid=1`) с выровненным по 32 MiB аллокатором `iovad_init(0x2000000, 0x20000000)` (`1987c4a`), поднимает SMC и MTP RTKit (с обработкой `RTKIT_EP_OSLOG GetBuf` — `dababe7`), загружает `tpmtfw` в MTP, поднимает интерфейсы клавиатуры (`kbd_iface=2`) и трекпада (`mt_iface=1`), и маппит 3 банка DockChannel (`irq`, `cfg`, `data`) в Stage-2.
  3. При тёплом `exit-guest` вызывается `hv_win_mtp_quiesce()`, оставляющий SMC+MTP RTKit живыми (`g_mtp.booted = true`), поэтому повторный `boot-uefi` мгновенно делает **warm re-attach** (`d108569`). Полное выключение `hv_win_mtp_shutdown()` выполняется только перед `P_REBOOT`.

---

## 3. Прошивка EDK2 (`AsiWinPkg`) и динамический ACPI (`asi-acpigen`)

- **Нативная сборка EDK2:** [firmware/build_uefi.sh](../firmware/build_uefi.sh) собирает `AsiWinPkg` на macOS с `CLANGDWARF` (Homebrew LLVM 22) за `~4.5 с` без Docker/Lima, выдавая `3.00 MiB` ARM64 Image-совместимый `.fd` (`ARM\x64` по смещению `+0x38`).
- **Ключевые DXE-драйверы `AsiWinPkg`:**
  - `AsiWinAcpiDxe` — в рантайме считывает FDT от EL2/m1n1 и вызывает freestanding C11 библиотеку `asi_acpi` (`acpi/src/`), формируя `MADT` rev 6, `PPTT` rev 3 (с реальной иерархией кэшей L1I/L1D/L2), `GTDT`, `FADT` (с флагом **`LOW_POWER_S0_IDLE_CAPABLE`** для Modern Standby S0ix), `TPM2`, `MCFG`, `DBG2` и компилированный `DSDT` (включая состояния **`_LPI`**, узлы USB-C PHY **`ATC0`/`ATC1`** и камеру **`CAM0`**).
  - `AsiWinSmbiosDxe` — публикует SMBIOS 3.0 с моделью Mac и параметрами памяти/CPU.
  - `AppleVgicSelfTestDxe` — выполняет 53 проверки соответствия vGICv3 до запуска `bootmgfw.efi`.
  - `AppleAnsDxe` — UEFI-драйвер хранилища с корректным `EFI_DEVICE_PATH_PROTOCOL` и `Device-nGnRE`.
  - `AsiWinSimpleFbDxe` — регистрирует `EFI_GRAPHICS_OUTPUT_PROTOCOL` (GOP) поверх `simple-framebuffer` из FDT (`0xBD0000000` shadow FB в 30-битном режиме).
  - `AsiWinRamDiskDxe` — ищет `/reserved-memory` (`compatible = "asi,ramdisk"`), проверяет 4 KiB трейлер `WRAMDSK1` по `CalculateCrc32` и регистрирует `BlockIo` для `bootmgfw.efi`.
- **Динамический ACPI (`acpi/`):** 7 профилей SoC, `1 086` C-проверок, `0` ошибок/предупреждений `iasl`, byte-identical roundtrip `iasl -d`.

---

## 4. Ядро Windows 11 ARM64, 7 драйверов и пользовательский Vulkan ICD мост

Все 7 kernel-драйверов построены по единой двухслойной архитектуре (и после правки `[AppleAgx_Inst.NT]` проходят аудит `prepare_whql_submission.py --audit` с **7/7 PASS, 0 errors, 0 advisories**):
- **`core/`** — полностью переносимый freestanding C11 код аппаратных протоколов (тестируется на macOS с ASan/UBSan в Tier 1).
- **`win/`** — тонкая WDK-обёртка под Windows 11 ARM64 (StorPort, KMDF+VHF, WDDM 3.1/3.2 KMDOD, ACX, PoFx PEP / BattC / UcmTcpciCx / ATC-PHY, WiFiCx, Camera ISP).

| Компонент | Фреймворк Windows | ACPI / PCI ID / Интерфейс | Честный статус |
|---|---|---|---|
| `AppleAns.sys` (`1.0.0.5`) | StorPort Miniport (`StartType=0`) | `ACPI\APPL8112`, `APPL6041`, `_CID APPL0003` | **Live M2 PASS** + WDK подписан + Tier-1 |
| `AppleInput.sys` (`1.0.0.5`) | KMDF 1.33 + VHF (`LowerFilters="Vhf"`) | `ACPI\APPL0004` (MTP), `APPL0001` (SPI) | **Live M2 PASS** + WDK подписан + Tier-1 |
| `AppleAgx.sys` (`1.0.0.3`) | WDDM 3.1/3.2 KMDOD + External Target #1 + `DxgkDdiEscape` (`ASI_AGX_OP_*`, 10 opcodes) | `ACPI\APG08112`, `APG06041`, `_CID APPL0002` (`[AppleAgx_Inst.NT]`) | **Wave 3 host-tested** (база `1.0.0.2` подписана; `1.0.0.3` ждёт WDK-пересборки и live M2) |
| `drivers/apple-agx-vk/` | Mesa Honeykrisp Vulkan ICD + winsys-мост + DXVK/vkd3d-proton | User-mode `DxgkDdiEscape` (`ASI_AGX_OP_*`) -> `AppleAgx.sys` | **Wave 3 winsys/host-tested** (`phase3_driver_apple_agx_vk`); полная Meson-сборка `vulkan_asahi.dll` и live 3D M2 впереди |
| `AppleAudio.sys` (`1.0.0.1`) | KMDF 1.33 + ACX + Q31 Speaker DSP | `ACPI\APA08112`, `APA06041`, `_CID APPL0005` | WDK подписан + Tier-1 (`10/10`), ждёт live M2 |
| `ApplePower.sys` (`1.0.0.3`) | KMDF 1.33 (PEP/SMC/UCM + `ATC-PHY` DP 1.4 Alt-Mode + `LKSB`/ALS) | `ACPI\APPL0006`, `APPL0007`, `APPL0008`, `ATC0`/`ATC1` | **Wave 3 host-tested** (база `1.0.0.2` подписана; `1.0.0.3` ждёт WDK-пересборки и live M2) |
| `AppleWlanBt.sys` (`1.0.0.1`) | KMDF 1.33 + WiFiCx + PCIe BT HCI | `PCI\VEN_14E4&DEV_{4434,4433,4425,5F72,5F71,5F69}` | WDK подписан + Tier-1 (`6/6`), ждёт live M2 |
| `AppleCamera.sys` (`1.0.0.1`) | KMDF 1.33 ISP (fw/cal loader + 4-slot `1080p/720p NV12/YUY2` + `KSCATEGORY_VIDEO_CAMERA`) | `ACPI\APC08103`..`APC06041`, `_CID APPL000B` (`CAM0`) | **Wave 3 host-tested** (база `1.0.0.0` подписана; `1.0.0.1` ждёт WDK-пересборки и live M2) |

### 4.1 Архитектура пользовательского 3D-пути: Mesa Honeykrisp Vulkan ICD + DXVK / vkd3d-proton (`drivers/apple-agx-vk/`)
- Вместо ожидания многомесячного написания проприетарного DXIL-компилятора с нуля и покупки дорогого EV-сертификата, Wave 3 соединяет открытый Vulkan-драйвер **Mesa Honeykrisp** с `AppleAgx.sys` (`1.0.0.3`) через легковесный мост **`DxgkDdiEscape` (`ASI_AGX_OP_*`, 10 Asahi-DRM опкодов)**.
- Поверх Vulkan ICD работают стандартные слои **DXVK** (D3D9/10/11 → Vulkan) и **vkd3d-proton** (D3D12 → Vulkan), что открывает бесплатный (без EV-сертификата) путь для **CS:GO / CS2** (VAC — user-mode античит) и Steam-игр на Windows 11 ARM64.
- **Честная граница готовности:** ABI `ASI_AGX_OP_*` и winsys-мост реализованы и проверяются на хосте (`make -C drivers/apple-agx-vk test` в `tools/check_stack.py`); для реального 3D-рендера на железе ещё требуются полная Meson-сборка `vulkan_asahi.dll` под Windows ARM64 и живой GPU ASC bring-up на M2 Air.

---

## 5. Карты памяти: M2 Air (`T8112`, 36-bit PA) vs M4 Max (`T6041`, 42-bit 1 TB PA)

```mermaid
flowchart LR
    subgraph M2["Apple M2 Air (T8112 / Mac14,2 — 36-bit PA, 16 GiB RAM)"]
        direction TB
        M2_1["0x0_F000_0000 — vGIC GICD (64 KiB)<br/>0x0_F100_0000 — vGIC GICR (1 MiB, 8 CPUs)<br/>0x0_FFFF_C000 — GICv2m MSI Frame"]
        M2_2["0x2_0400_0000 — AGX0 SGX (64 MiB)<br/>0x2_3520_0000 — COM0 UART0<br/>0x2_4EB1_4000 / 30000 / 34000 — DockChannel MTP<br/>0x2_7740_8000 — ANS2 MBOX | 0x2_7BCC_0000 — ANS2 NVMe"]
        M2_3["0x5_0228_0000 — XHC1 usb-drd1 (Port 1)<br/>0x6_9000_0000 — PCI0 ECAM (256 MiB)"]
        M2_4["0x8_0000_0000 — DRAM Start (m1n1 @ 0x802C94000..0x80D060000)<br/>0x8_8000_0000 — Windows Guest RAM (4 GiB, identity Stage-2)<br/>  +0x0020_0000: ASI_WIN_EFI-t8112-hvc.fd<br/>  +0x0100_0000: Guest DTB"]
        M2_5["0x9_8000_0000 — winram-l4-signed.img (701 MiB + WRAMDSK1)<br/>0xB_D000_0000 — 30-bit Shadow FB (16 MiB BGRX8, WC)<br/>0xB_D200_0000 — tpmtfw-j413.bin (79 KiB, 0xc16)<br/>0xB_DE56_8000 — TZ0 (защищённая зона Apple)<br/>0xB_E18B_0000 — HW DCP 30-bit FB (2560x1664)"]
        M2_1 --> M2_2 --> M2_3 --> M2_4 --> M2_5
    end

    subgraph M4["Apple M4 Max (T6041 / Mac16,5 — 42-bit PA, 48 GiB RAM)"]
        direction TB
        M4_1["0x0_FFFF_C000 — GICv2m MSI Frame (192 SPIs: 512..703)"]
        M4_2["0x2_8800_0000 — AGX0 SGX G16X (55 MiB)<br/>0x3_8A28_0000 — XHC1 usb-drd1 (Port 1, AIC3 1651 -> SPI 704)<br/>0x4_0960_0000 — ANS2 ASC (+0x8000 MBOX) | 0x4_0DC5_0000 SART<br/>0x4_0DCC_0000 — ANS2 NVMMU (split-BAR) | 0x4_4DCC_0000 NVMe"]
        M4_3["0x4_2920_0000 — COM0 UART0 (AIC3 1559 -> SPI 713)<br/>0x5_0C60_0000 — SMC | 0x5_14B0_0000 — DockChannel MTP<br/>0x1C_B000_0000 — PCI0 ECAM (256 MiB, buses 0..8)"]
        M4_4["0x50_0000_0000 — vGIC GICD (42-bit PA window)<br/>0x51_0000_0000 — vGIC GICR (2 MiB, 16 CPUs: 4E+6P+6P)"]
        M4_5["0x100_0000_0000 — 1 TB DRAM Base (48 GiB LPDDR5)<br/>  0x100_xxxx_xxxx..0x10C_0000_0000 (< 4 TB TCR_IPS_4TB)<br/>  Stage-2 SL0=2 (L1 start), T0SZ=22, VTCR_PS=3, 32 MiB aligned"]
        M4_1 --> M4_2 --> M4_3 --> M4_4 --> M4_5
    end
```

### Сводная таблица архитектурных различий M2 vs M4 Max

| Параметр | Apple M2 Air (`Mac14,2` / `T8112`) | Apple M4 Max (`Mac16,5` / `T6041`) |
|---|---|---|
| **Разрядность PA / Stage-2** | 36-bit (`PARange = 1`), `DRAM @ 0x800000000` | 42-bit (`PARange = 3`, `SL0 = 2`, `T0SZ = 22`), `DRAM @ 0x10000000000` |
| **Топология CPU** | 8 ядер (`4E + 4P`, 2 кластера) | 16 ядер (`4E + 6P + 6P`, 3 кластера Brava) |
| **Контроллер прерываний** | AICv2 (`max_irq` ~1200) | AICv3 (`0x502400000`, `max_irq = 4096`, `stride = 0x4A00`) |
| **Частота `CNTFRQ_EL0`** | 24 МГц (`PMCCNTR = CNTPCT * 100`) | 1 ГГц (`PMCCNTR = CNTPCT * 4`) |
| **Apple sysregs / WFI** | `apple_sysregs_unlocked = true`, `CYC_OVRD_WFI_MODE(2)` | `apple_sysregs_unlocked = false`, `exc_guard` + `HCR_EL2.TWI` -> `WFE` |
| **ANS2 NVMe BAR / SART** | Unified BAR (`0x27BCC0000`), SARTv3, IRQ `724` (1:1) | Split BAR (`NVMe 0x44DCC0000`, `NVMMU 0x40DCC0000`), SARTv3/v4, IRQ `2583 -> SPI 712` |
| **Ввод (Клавиатура / Трекпад)** | DockChannel MTP (`0x24EB14000/30000/34000`, IRQ `850`) | DockChannel MTP (`0x514B00000/14000/30000`, IRQ `776`) |
| **GPU AGX** | G14G (`0x204000000`, `0x4000000`), 9 perf states | G16X (`0x288000000`, `0x3758000`) |
| **Аудио кодеки** | 4× `SN012776` + `CS42L84` на **`i2c3`** (`0x4B`), ADMAC IRQ `760` | 6× `SN012776` + `CS42L84` на **`i2c2`** (`0x4B`), ADMAC IRQ `754/757` |
| **Wi-Fi / Bluetooth** | Broadcom BCM4387 C2 (`14E4:4434` / `5F72`) | Broadcom BCM4387/4388 C2 (`hostomel.trx`, `14E4:4434` / `5F72`) |
