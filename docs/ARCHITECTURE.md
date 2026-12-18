# Сквозная архитектура стека Windows 11 ARM64 на Apple Silicon (`HEAD f107c09`)

## 1. Почему необходим тонкий слой EL2 (Thin Hypervisor)

Немодифицированное ядро **Windows 11 Pro ARM64** (`ntoskrnl.exe` + `hal.dll`) предъявляет жёсткие архитектурные требования, которые аппаратно отсутствуют на Apple Silicon (`M1`–`M4`):
1. **Контроллер прерываний ARM GICv3 в MADT:** `hal.dll` жёстко требует `GICD`/`GICR` и модель **lazy-IRQL** с аппаратным `ICC_PMR_EL1` / running-priority preemption. В контроллерах Apple **AICv1 / AICv2 / AICv3** нет аппаратного маскирования по приоритету и нет GICv3-регистров, а интерфейс расширений HAL (`halext`) закрыт под NDA Microsoft. На **Apple M4 (`T8132`)** аппаратный блок CPU-стороны GICv3 (`ICH_LR0..7_EL2`) задействуется напрямую через zero-trap режим **Direct ICC** (`HV_WIN_FLAG_VGIC_DIRECT_ICC`, бит 25).
2. **Таймеры Apple FIQ:** таймеры ARM Generic Timer на Apple Silicon приходят в **EL2 FIQ** (через `VM_TMR_FIQ_ENA_EL2`), а не как стандартные GIC PPI `27`/`30`.
3. **Разделение 4 KiB CPU и 16 KiB GPU UAT / DART / Stage-2:** ядра Apple Silicon аппаратно поддерживают **4 KiB страницы в EL1/EL0** (`ID_AA64MMFR0_EL1.TGran4`), поэтому Windows работает нативно без патчей ядра. Но аппаратный Stage-2, GPU UAT и DART работают на **16 KiB страницах**, а совместное использование `VMID=0` сбрасывает TLB GPU при каждой CPU-инвалидации.
4. **Специфика M4 SPTM/GL2, WFI, PMU и изоляции macOS:** на M4 `apple_sysregs_unlocked == false` (`CYC_OVRD` заблокирован — требуется `HCR_EL2.TWI` → `WFE`); нестандартный Apple PMU вызывает `EC=0x3F`; а в dual-boot с macOS необходима жёсткая аппаратная изоляция APFS и защищённого хранилища `ASIWIN_EL2_VAULT` от скомпрометированного гостя.

Поэтому используется **минимальный EL2-гипервизор** ([patches/m1n1/asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)): нулевая эмуляция CPU, нулевая эмуляция GPU/NVMe/USB/MTP-данных — EL2 обеспечивает `vGICv3`, `PSCI`, изоляцию `VMID=1` vs UAT `VMID=0`, **Wave 12 безопасность на границе EL2** и опциональную **Wave 13 вложенную виртуализацию `FEAT_NV2`**.

```mermaid
flowchart TB
    subgraph HW["Аппаратный уровень Apple Silicon: M4 T8132 (Live) · M2 T8112 (Live) · M4 Pro/Max T6040/T6041"]
        CPU["ARMv8.5 / ARMv9.2 CPU<br/>EL1/EL0 4 KiB native · M4 ICH_LR0..7 & FEAT_NV2"]
        AIC["Apple AICv2 / AICv3 + Fast IPI + FIQ Timers"]
        DCP["DCP 10-bit Display P3 / 30-bit Retina"]
        ANS["ANS2 NVMe (Unified / Split-BAR) + SARTv3/v4 + RTKit"]
        MTP["DockChannel MTP + SMC + AOP + ISP17 + ANE H14/H16 + AVD/AVE"]
        USB["DWC3 USB-C xHCI + APCIE (BCM4387/4388) + DART-T8110"]
        GPU["AGX GPU G14G / G16G / G16X<br/>16 KiB UAT (VMID=0)"]
    end

    subgraph EL2["EL2 Thin Hypervisor (Wave 11–13 · specs/platform_abi.json)"]
        CORE["vGICv3 + Direct ICC (bit 25) · PSCI SMP/S0ix · VMID=1 vs UAT VMID=0<br/>SENR 0x0F4008000 · CPPC v3 0x0F4009000 · VUART0 0x0F400C000 (SPI 717)"]
        W12["Wave 12 EL2 Security (hypervisor/el2_security/)<br/>ANS2 LBA-Firewall + Compacted Virtual GPT (bit 32) · 64 MiB AEAD Vault<br/>DART DMA Lockdown (bit 33) · 16 KiB Stage-2 W^X (bit 28)<br/>Persistent CRB fTPM 2.0 (0x0F4000000) · Auth NVRAM (HVC 0xC6000040, bit 31)<br/>4 MiB RAMOOPS Blackbox (HVC 0xC6000041, bit 34) · Ed25519 A/B (HVC 0xC6000042)"]
        W13["Wave 13 M4 FEAT_NV2 (Profile B security_nv2, bits 29..30, HVC 0xC6000043)<br/>VNCR_EL2 · 4K-over-16K Shadow S2 (VMID 0 reserved for AGX) · vICH_LR Mux"]
    end

    subgraph UEFI["EL1 UEFI: EDK2 AsiWinPkg (Quiet RELEASE ~14.5 s) + Dynamic ACPI (asi-acpigen)"]
        ACPI["AsiWinAcpiDxe (Multi-SoC): MADT, PPTT, GTDT, FADT (S0ix), TPM2, MCFG, SPCR/DBG2, DSDT (_LPI, _CPC v3)"]
        SECBOOT["Measured Boot (AsiWinTpm2ConfigDxe + Tcg2Dxe) · Opt-in Secure Boot (4 MiB FD, AuthVariableLib)<br/>AsiWinNvVarsDxe (ASINV02, 512 KiB) · AsiWinBlackboxDxe · AsiWinSmbiosDxe (UUIDv5)"]
    end

    subgraph WIN["EL1/EL0: Unmodified Windows 11 Pro ARM64 (26300.9457)"]
        NT["bootmgfw.efi -> winload.efi -> ntoskrnl.exe / hal.dll (+ Profile B hvax64.exe)"]
        WDK["10 In-Repo WDK Drivers<br/>AppleAns · ApplePower · AppleWlanBt · AppleBt · AppleAudio<br/>AppleInput (+AsiKbdBacklight) · AppleAgx · AppleMedia (+Mft) · AppleCamera · AppleAne"]
        GLASS["3 Live M4 Borealis/Glass Drivers + 8 Mesa UMDs<br/>AppleAgxWddm 0.1.895.14 · AppleAne 2.0.7.2 (MCDM NPU 0) · AppleIsp 1.0.0.22<br/>vulkan_asahi (+_ec) · AuroraD3D11 (ARM64X) · AuroraD3D12 (ARM64X)"]
    end

    HW <--> EL2
    EL2 --> UEFI
    UEFI --> WIN
    WDK -.-> HW
    GLASS -.-> GPU
```

---

## 2. Единый контракт ABI платформы (`specs/platform_abi.json`)

Все межслойные идентификаторы (`EL2` ↔ `EDK2` ↔ `Windows драйверы` ↔ `SwiftUI Installer`) генерируются и проверяются из единого источника истины **[specs/platform_abi.json](../specs/platform_abi.json)** через `python3 tools/gen_platform_abi.py --check` и `tools/verify_specs.py` (Checks 19–23).

### 2.1 Реестр ключевых SMCCC64 HVC (`0xC6000000 .. 0xC6000043`)

| HVC ID | Имя макроса | Волна / Подсистема | Назначение и граница безопасности |
|---|---|---|---|
| `0xC6000000..0E` | `WEL2_VERSION`, `CONSOLE_WRITE`, `ANS_RESET`, `DISPLAY_BRIGHTNESS`, `KBD_BACKLIGHT`, `AOP_MIC_CTRL`, `VLINK_*` | Wave 11 Core | Базовые системные сервисы EL2, подсветка дисплея/клавиатуры, AOP-микрофон и USB-C VLink |
| `0xC6000010..13` | `HV_WIN_HVC_VMID_QUERY`, `UAT_TLBI_{ASID,VA,ALL}` | Wave 11 GPU | Lock-free UAT TLBI брокер с переключением на зарезервированный `VMID 0` (`dsb oshst`) |
| `0xC6000020..22` | `WEL2_PCIE_DART_{MAP,UNMAP,INFO}` | Wave 11 PCIe | Управление PCIe DART IOVA и диагностика DMA-ошибок |
| `0xC6000030..31` | `HV_WIN_HVC_USB_{RECYCLE,STATUS}` | Wave 11 xHCI | Горячий перезапуск DWC3 xHCI хоста и статус tether-порта |
| `0xC6000034..3C` | `AGX_INFO/PS_GFX`, `CAM_INFO/CTRL`, `SLEEP_CTRL`, `TPM_NV`, `PMC_FLOOR`, `ANE_INFO/CTRL` | Wave 11 HW | Handoff WDDM GPU (`AGG1`), Camera ISP (`0xC6000039` строго только ISP!), S0ix (`0x37`), fTPM NV (`0x38`), M4 PMC DRAM floor (`0x3A`), ANE (`0x3B..3C`) |
| **`0xC6000040`** | **`HV_WIN_HVC_NVRAM`** | **Wave 12 NVRAM** | EL2-приватный аутентифицированный UEFI NVRAM (`ASINV02`), запечатываемый в `ASIWIN_EL2_VAULT`, блокировка `EndOfDxe` |
| **`0xC6000041`** | **`HV_WIN_HVC_BLACKBOX`** | **Wave 12 Blackbox** | 4 MiB RAMOOPS crash-only blackbox: строго исходящие `OP_QUERY(0)` и `OP_READ_AND_WIPE(1)`, ноль входящего управления и ноль секретов |
| **`0xC6000042`** | **`HV_WIN_HVC_BOOT_HEALTH`** | **Wave 12 A/B** | Подтверждение здоровой загрузки слота (`BOOT_HEALTHY` от `AsiWinHealthSvc`), снятие 120 с WDT и телеметрия откатов |
| **`0xC6000043`** | **`HV_WIN_HVC_NV2_CTRL`** | **Wave 13 `FEAT_NV2`** | Read-only телеметрия и статус вложенной виртуализации Apple M4 `FEAT_NV2` |

### 2.2 Фиксированные окна EL2 MMIO и карта GICv3 SPI (`specs/platform_abi.json`)

| Окно MMIO / SPI | Адрес / Номер | Назначение |
|---|---|---|
| **`TPM0`** | `0x0F4000000` (`0x5000`, 5 localities) | Канонический CRB fTPM 2.0 (`Control Area +0x40`, `Data Buffer +0x80`, `0xF80` B) |
| **`SENR`** | `0x0F4008000` (`0x1000`, 16 KiB S2 с `CPPC`) | Unified EL2 Sensor/Control (`THERM_CAP_PCT +0x68`, `STANDBY_FLOOR +0x6C`, `SENR_CAPS +0x70`) |
| **`CPPC`** | `0x0F4009000` (`0x1000`, stride `0x40`/CPU) | ACPI 6.5 CPPC v3 регистры частот/обратной связи для планировщика Windows |
| **`VUART0`** | `0x0F400C000` (`0x1000`) / **SPI `717`** | Виртуальный ARM PL011 для `SPCR`/`DBG2` (`EMS/SAC` и WinDbg KD) |
| **PCIe MSI Pool** | **SPI `512 .. 703`** (192 вектора) | Исключительное окно GICv2m MSI Frame (коллизии аппаратных IRQ запрещены Check 16) |
| **Platform Remap Pool** | **SPI `704 .. 722`** | `704..707` `XHC1`, `708..711` `XHC2`, `712` `ANS0`, `713` `COM0`, `714` `AGX0`, `715` `CAM0`, `716` `GED0`, `717` `VUART0`, `718` `GFX-ASC`/`AVD0`, `719..721` `AppleMedia`, `722` `ANE0` |

### 2.3 Профили загрузки (`explicit_win_flags` 64-bit)

- **Wave 11 базовая маска (биты `0..27` заморожены):** `0x0000000001cf13bf` (`wave11`) и `0x0000000003cf13bf` (`wave11_direct_icc`, включает `BIT(25)` `HV_WIN_FLAG_VGIC_DIRECT_ICC`).
- **Profile A — Gaming / Maximum Performance (`gaming_wx`, `0x0000000793cf13bf`):** Wave 11 Direct ICC + **Wave 12 Security** (`BIT(28)` `THIN_EL2_WX` | `BIT(31)` `NVRAM_AUTH` | `BIT(32)` `ANS_LBA_FIREWALL` | `BIT(33)` `DMA_DART_LOCKDOWN` | `BIT(34)` `BLACKBOX_RAMOOPS`). 100% нативный FPS в играх + полная изоляция macOS + BitLocker + Secure Boot + `W^X`.
- **Profile B — Security + Dev (`security_nv2`, `0x00000007f3cf13bf`):** Profile A + **Wave 13 `FEAT_NV2`** (`BIT(29)` `NV2_NESTED` | `BIT(30)` `NV2_VBS`). Нативные Hyper-V, WSL2 и (при WHQL-подписанных драйверах) VBS/HVCI на M4 с обязательной резервной записью BCD `{asiwin-thin-el2}`.

---

## 3. EL2-гипервизор: ядро Wave 11, безопасность Wave 12 и `FEAT_NV2` Wave 13

Исходный патч гипервизора: [patches/m1n1/asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch); модули безопасности Wave 12–13 в репозитории: [`hypervisor/el2_security/`](../hypervisor/el2_security/).

### 3.1 Ядро EL2 (`vGICv3`, `PSCI`, `VMID=1` vs `VMID=0`, `CPPC v3`)
- **Direct ICC на M4 (`BIT(25)` `HV_WIN_FLAG_VGIC_DIRECT_ICC`):** использует аппаратные регистры списков прерываний `ICH_LR0..7_EL2` на M4 для zero-trap `ICC_PMR_EL1` / `ICC_IAR1_EL1` / `ICC_EOIR1_EL1`, резко сокращая EL2-выходы в играх и при интенсивном I/O. На M1/M2 сохраняется проверенный lock-free FIQ fast path (`VENG1=0`, `HCR_EL2.VI`).
- **`hv_win_psci`:** поддержка многокластерных топологий (`T8132` 6E+4P, `T8112` 4E+4P, `T6040` 4E+5P+5P, `T6041` 4E+6P+6P), `CYC_OVRD_WFI_MODE(2)` на M1–M3 vs `exc_guard` + `HCR_EL2.TWI` → `WFE` на M4 (`apple_sysregs_unlocked == false`), S0ix (`HVC 0xC6000037`) и чистый автономный PMU power-off (`SMC MBSE="offw"`) / `wdt_reboot()`.
- **Изоляция GPU UAT (`hv_win_vmid.c`):** Windows Stage-2 использует `VMID = 1`, тогда как GPU AGX UAT эксклюзивно закреплён за `VMID = 0`. Это правило строго сохраняется и в Wave 13 `FEAT_NV2` (`agx_uat_tlbi_reserved_vmid = 0`).

### 3.2 Wave 12: Безопасность на границе EL2 (`hypervisor/el2_security/`)

1. **TOCTOU-безопасный `ANS2` LBA-Firewall + Compacted Virtual GPT ([`ans_firewall/`](../hypervisor/el2_security/ans_firewall/), `BIT(32)`):**
   - Перехватывает 3 критические 16 KiB MMIO-страницы ANS2 (`CTRL +0x00000`, `DOORBELL +0x24000`, `NVMMU +0x28000`) и исполняет команды через **EL2-приватные shadow-очереди и shadow-буферы DSM** — гость физически не может подменить SQE/PRP/DSM после проверки (нулевой TOCTOU).
   - Блокирует опасные Admin-команды (`FORMAT_NVM 0x80`, `SANITIZE 0x84`, `FW_COMMIT/DOWNLOAD`, `NS_MGMT/ATTACH`, `SECURITY_SEND/RECV`, vendor `>= 0xC0`) и любые I/O операции (`READ`/`WRITE`/`COMPARE`/`WRITE_ZEROES`/`DSM TRIM`) за пределами allow-list разделов Windows.
   - **Compacted Virtual GPT:** при чтении LBA `0..33` и резервной GPT EL2 синтезирует санитизированную таблицу GPT, в которой разделы macOS APFS, ISC, Recovery и `ASIWIN_EL2_VAULT` полностью скрыты, а разрешённые разделы Windows (`WINESP`, `WIN11`, `WIN_GAMES`) плотно упакованы в слоты `0..N-1` с пересчитанными CRC-32. SART дополнительно ограничивается строго гостевой RAM.
2. **64 MiB AEAD Vault ([`vault/`](../hypervisor/el2_security/vault/), GPT Type GUID `A51E1200-BA07-4F7D-8C2A-E127A0170001`):**
   - EL2-приватный раздел `ASIWIN_EL2_VAULT` (магия `ASIVAULT`, 4 KiB блоки, атомарные A/B ping-pong слоты с монотонным счётчиком поколений против rollback).
   - Ключи шифрования выводятся через **HKDF-SHA256** из неизменяемого аппаратного отпечатка SoC (`ECID` + `die-id` + `board-id` + `/serial-number`); данные запечатываются **ChaCha20-Poly1305 AEAD**. Хранит состояние fTPM 2.0, аутентифицированный NVRAM (`ASINV02`) и метаданные A/B слотов.
3. **DART DMA Lockdown & 16 KiB Thin-EL2 `W^X` ([`dma_wx/`](../hypervisor/el2_security/dma_wx/), `BIT(33)` & `BIT(28)`):**
   - Заменяет небезопасный `BYPASS_DART` на реальную **16 KiB IOMMU-трансляцию DART-T8020/T8110** (`TCR_XLAT_EN` + `PROTECT_TTBR`/`CONFIG_LOCK`, без `BYPASS_DART` для DMA-SID, с сохранением точечных аппаратных MSI bypass-SID) для USB и PCIe, гарантируя, что ни одно устройство не сделает DMA в память EL2, MMIO или буферы Vault; сами BAR-регистры DART вырезаются из гостевого Stage-2.
   - **16 KiB Stage-2 `W^X` (`HV_WIN_FLAG_THIN_EL2_WX`):** в режиме Profile A защищает страницы кода гостевого ядра от одновременной записи и исполнения на границе EL2; дополняется санитайзером страницы `SENR` (`0x0F4008000`).
4. **Персистентный CRB fTPM 2.0 + BitLocker + UEFI Secure Boot + Auth NVRAM ([`ftpm_bitlocker/`](../hypervisor/el2_security/ftpm_bitlocker/), [`nvram_auth/`](../hypervisor/el2_security/nvram_auth/), `HVC 0xC6000040`):**
   - Поскольку AP не имеет доступа к Apple SEP RNG/ключам при bare-metal загрузке, fTPM использует **NIST SP 800-90A HMAC-SHA256-DRBG** (энтропия ARMv8.5 `RNDR`/`RNDRRS` + джиттер `CNTPCT_EL0`/PMU + аппаратный seed), а NV/иерархии/ключи BitLocker запечатываются в `ASIWIN_EL2_VAULT`.
   - `HVC 0xC6000040` обслуживает `512 KiB` аутентифицированный NVRAM (`ASINV02`, `64 KiB` на переменную для `dbx`, защита от отката по `TimeStamp`/`MonotonicCount` и необратимая блокировка `OP_LOCK_END_OF_DXE` на `EndOfDxe`).
5. **4 MiB RAMOOPS Blackbox & Ed25519 A/B Rollback ([`blackbox_ab/`](../hypervisor/el2_security/blackbox_ab/), `HVC 0xC6000041` & `0xC6000042`):**
   - 4 MiB выделенный буфер RAMOOPS переживает тёплый ребут, хранит регистры сбоя EL2, per-CPU PC, последние 256 trace-событий и 64 KiB очищенного от секретов лога (`ASIBB01\0`, двойной CRC-32). Интерфейс `0xC6000041` строго односторонний (read-and-wipe).
   - Подписанная 160-байтовая секция `ASISIG00` в `ASIBOOT0` проверяется встроенным верификатором **RFC 8032 Ed25519** с защитой от anti-rollback. Неподтверждённый тестовый слот (`Slot B`) после **3 неудачных загрузок** или таймаута **120 с WDT** (если `AsiWinHealthSvc` не вызвал `HVC 0xC6000042 BOOT_HEALTHY`) автоматически откатывается на здоровый `Slot A` без участия macOS или 1TR.

### 3.3 Wave 13: Вложенная виртуализация Apple M4 `FEAT_NV2` ([`nv2_nested/`](../hypervisor/el2_security/nv2_nested/), `HVC 0xC6000043`)
- Активируется в **Profile B (`security_nv2`, `BIT(29)` `HV_WIN_FLAG_NV2_NESTED` | `BIT(30)` `HV_WIN_FLAG_NV2_VBS`)** на кремнии Apple M4 (`T8132`).
- **`hv_win_nv2_state`:** виртуализирует системные регистры L1 EL2 через аппаратный **`VNCR_EL2`** (ARMv8.4 `FEAT_NV2`).
- **`hv_win_nv2_s2`:** строит **Shadow Stage-2** для 4 KiB таблиц `hvax64.exe` поверх аппаратной **16 KiB гранулы Stage-2 Apple M4**, отслеживая sub-page `W^X` разбиения через fault-and-flip и **жёстко резервируя `VMID 0` за AGX GPU UAT TLBI**.
- **`hv_win_nv2_gic_timer`:** перехватывает `ICH_*_EL2` L1-гипервизора и аппаратно мультиплексирует виртуальные `vICH_LR*` напрямую в реальные M4 `ICH_LR0..7_EL2` вместе с вложенными таймерами CNTHP/CNTHV.

---

## 4. Прошивка EDK2 (`AsiWinPkg`) и динамический ACPI (`asi-acpigen`)

- **Quiet `RELEASE` EDK2 UEFI (`~14.5 с` холодный старт):** [firmware/build_uefi.sh](../firmware/build_uefi.sh) собирает `AsiWinPkg` на macOS через Homebrew LLVM (`CLANGDWARF`) для `t8132`, `t8112`, `t6040`, `t6041`, `qemu-virt`. В конфигурации `RELEASE` автоматически включается `--quiet` и отключается отладочный вывод (`--no-selftest`), сокращая холодный старт до рабочего стола до **`~14.5 с`**.
- **Measured Boot и Opt-in Secure Boot ([SecureBoot/README.md](../firmware/AsiWinPkg/SecureBoot/README.md)):**
  - По умолчанию (3 MiB FD) активен Measured Boot: `AsiWinTpm2ConfigDxe` (в `APRIORI DXE` строго до `Tcg2Dxe`) валидирует CRB fTPM `0x0F4000000` и измеряет прошивку/SMBIOS/GPT/`bootmgfw.efi` в PCR `0/1/2/4/5/7`.
  - Флаг `--secure-boot` автоматически переключает образ на **4 MiB FD** (`ws-<soc>-<con>-sb`) и подключает `OpensslLibCrypto`, `AuthVariableLib`, `DxeImageVerificationLib`, `SecureBootConfigDxe` и `EnrollFromDefaultKeysApp`.
- **Ключевые DXE-драйверы `AsiWinPkg`:**
  - `AsiWinAcpiDxe` + `asi-acpigen` (`acpi/src/`): `MADT` rev 6, `PPTT` rev 3, `GTDT`, `FADT` (с `LOW_POWER_S0_IDLE_CAPABLE`), `TPM2`, `MCFG`, `SPCR`/`DBG2`, `DSDT` (`_LPI`, `_CPC` v3, `AGX0`/`APG2`, `MED0`, `ANE0`, `CAM0`, `PWRB`, `GED0`).
  - `AsiWinNvVarsDxe`: `512 KiB` аутентифицированный NVRAM (`ASINV02`) поверх ESP + `HVC 0xC6000040`.
  - `AsiWinBlackboxDxe`: вычитывает `HVC 0xC6000041` в `\EFI\ASIWIN\last_crash.bin` и парсит `\EFI\ASIWIN\boot.cfg`.
  - `AsiWinSmbiosDxe` (детерминированный UUIDv5), `AppleAnsDxe`, `AsiWinSimpleFbDxe`, `AsiWinRamDiskDxe`, `AppleVgicSelfTestDxe` (`53/53 PASS`).

---

## 5. Драйверный стек Windows 11 ARM64 (10 WDK + 3 Borealis/Glass + 8 Mesa UMD)

Подробная таблица версий, `_HID`/`_CID`, MMIO/IRQ и оптимизаций Wave 11 вынесена в [DRIVERS_AND_PERFORMANCE.md](DRIVERS_AND_PERFORMANCE.md). Краткая архитектура:
- **10 in-repo WDK-драйверов (`drivers/`, DCH ARM64 `/W4 /WX`):** каждый разделён на freestanding C11 `core/` (ASan/UBSan + кросс-проверка `aarch64-pc-windows-msvc -mgeneral-regs-only`) и WDK-обёртку `win/`: `AppleAns 1.0.0.13`, `ApplePower 1.0.0.27`, `AppleWlanBt 1.0.0.36`, `AppleBt 1.0.0.25`, `AppleAudio 1.0.0.33`, `AppleInput 1.0.0.19` (+ tray/OSD утилита `AsiKbdBacklight`), `AppleAgx 1.0.0.14`, `AppleMedia 1.0.0.8` (+ `AppleMediaMft.dll`), `AppleCamera 1.0.0.18`, `AppleAne 1.0.0.9`.
- **3 живых Borealis/Glass драйвера на M4 ([patches/glass/asiwin-m4-g16.patch](../patches/glass/asiwin-m4-g16.patch)):**
  - `AppleAgxWddm 0.1.895.14` (патч `0.1.895.13`): полноценный WDDM 3D GPU + `AppleDisplay` (10-bit P3 DCP), Pure-UMA VRAM, 66× ускоренный submit path.
  - `AppleAne 2.0.7.2`: драйвер **MCDM NPU 0** (отображается в Диспетчере задач Windows, `linked-kernel-stack 0x1350 < 0x2000`).
  - `AppleIsp 1.0.0.22`: живая 12MP Center Stage камера (ISP17) на M4.
- **8 пользовательских Mesa UMD ([patches/mesa/asiwin-m4-g16-va-layout.patch](../patches/mesa/asiwin-m4-g16-va-layout.patch)):** нативные ARM64 + ARM64EC/ARM64X библиотеки `vulkan_asahi`, `AuroraD3D11` и `AuroraD3D12` (обеспечивают нативный 3D-рендер для ARM64 и Prism x64 игр, включая Dota 2 и Hello Neighbor).

---

## 6. Сводная таблица архитектурных различий M2 (`T8112`) vs M4 (`T8132`) vs M4 Max (`T6041`)

| Параметр | Apple M2 (`Mac14,2` / `T8112`) | Apple M4 (`Mac16,13` / `T8132`) | Apple M4 Max (`Mac16,5` / `T6041`) |
|---|---|---|---|
| **Статус в проекте** | **Live-Verified (Permanent Install)** | **Live-Verified (Wave 11–13 Primary)** | **IODT Verified + QEMU/ASIBOOT0 Ready** |
| **Разрядность PA / Stage-2** | 36-bit (`PARange=1`), DRAM `0x800000000` | 42-bit (`PARange=3`, `SL0=2`), DRAM `0x10000000000` | 42-bit (`PARange=3`, `SL0=2`), DRAM `0x10000000000` |
| **Топология CPU** | 8 ядер (`4E + 4P`, ARMv8.5-A) | 10 ядер (`6E + 4P` Donan, ARMv9.2-A) | 16/14 ядер (`4E + 6P + 6P` Brava, ARMv9.2-A) |
| **Контроллер прерываний** | AICv2 (~1200 IRQ), `vGIC` `0xF0/0xF1000000` | **AICv3** + **Direct ICC `ICH_LR0..7_EL2`**, `0x50/0x5100000000` | **AICv3** (`0x502400000`, `>2583` IRQ), `0x50/0x5100000000` |
| **Apple sysregs / WFI / NV2** | `apple_sysregs_unlocked=true`, `CYC_OVRD_WFI_MODE(2)`, опц. `--tso` | `apple_sysregs_unlocked=false`, `HCR_EL2.TWI` → `WFE`, **`FEAT_NV2` live** | `apple_sysregs_unlocked=false`, `HCR_EL2.TWI` → `WFE`, `0x440F8` SError guard |
| **Частота `CNTFRQ_EL0`** | 24 МГц | 24 МГц / 1 ГГц `PMCCNTR` scaling | 24 МГц / 1 ГГц `PMCCNTR` scaling |
| **ANS2 NVMe & SART** | Unified BAR (`0x27BCC0000`), SARTv3, IRQ `724` | Split-BAR `NVME_T8132` + IOQ (`0x1200/08`), **SARTv4** | Split-BAR (`0x44DCC0000` / `0x40DCC0000`), SARTv3, IRQ `2583 -> SPI 712` |
| **GPU AGX** | `G14G` (39-bit UAT, 8–10c, `0x204000000`) | **`G16G`** (AGX3 42-bit UAT, 10c, `AppleAgxWddm 0.1.895.14` live) | `G16X`/`G16C` (AGX3 42-bit UAT, 32–40c, `0x288000000`) |
| **NPU (ANE)** | H14 16c (`15.8 TOPS`) | **H16 16c (`38.0 TOPS`, MCDM NPU 0 live)** | H16 16c (`38.0 TOPS`) |
| **Камера / Медиа** | 1080p ISP, AVD/AVE2/ProRes (без HW AV1) | **12MP IMX958 ISP17 live**, AVD/AVE + **HW AV1** | 12MP ISP, Dual AVE/AVD/ProRes + **HW AV1** |
| **Wi-Fi / Bluetooth** | BCM4387 C2 (`14E4:4433` / `5F71`) | **BCM4388 C2 Wi-Fi 6E (`14E4:4434` / `5F72`)** | BCM4388 C2 Wi-Fi 6E (`14E4:4434` / `5F72`) |
