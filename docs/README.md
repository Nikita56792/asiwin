# Native Windows 11 ARM64 на Apple Silicon (`M4` / `M2` · Multi-SoC)

База знаний и инженерная документация проекта **AsiWin** — нативной bare-metal загрузки **немодифицированной Windows 11 Pro ARM64** на компьютерах Apple Silicon через тонкий гипервизор EL2 (`m1n1` Windows Mode), нативную прошивку EDK2 (`AsiWinPkg`, Quiet `RELEASE` UEFI ~`14.5 с` + динамический ACPI `asi-acpigen`), **10 in-repo WDK-драйверов ARM64**, **3 живых Borealis/Glass драйвера M4** и **8 пользовательских Mesa UMD** (`Vulkan 1.4` / `D3D11` / `D3D12` ARM64X).

> **Актуальный срез репозитория:** `HEAD f107c09` (декабрь 2026, **Wave 11–13**).  
> **Живые проверенные платформы:** **Apple M4 (`Mac16,13` / `T8132` / `J715`, 10 ядер `6E+4P`)** и **Apple M2 (`Mac14,2` / `T8112` / `J413`, 8 ядер `4E+4P`, `15.2 GiB` RAM)**.  
> **Контракты HASE/SDD:** `tools/verify_specs.py` — **23 проверки** (включая SSOT `specs/platform_abi.json`, Wave 12 безопасность EL2 и Wave 13 `FEAT_NV2`).

---

## 1. Обзор проекта и архитектура решения

Проект решает задачу нативного dual-boot запуска Windows 11 ARM64 рядом с macOS без эмуляции CPU/GPU/NVMe/USB и без модификации ядра Windows (`ntoskrnl.exe` / `hal.dll`), с сохранением полной неприкосновенности `Macintosh HD`.

Стек состоит из четырёх уровней:
1. **Тонкий EL2-гипервизор ([asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch), ветки `m4-dcp` / `win11-multi-soc`)** — аппаратный `vGICv3` (включая zero-trap Direct ICC `ICH_LR0..7_EL2`, `BIT(25)`), `PSCI` SMP + S0ix, изоляция Stage-2 `VMID=1` от GPU UAT `VMID=0`, `SENR` (`0x0F4008000`) + `CPPC v3` (`0x0F4009000`), bare-metal handoff ANS2/MTP/xHCI/PCIe/AGX/DCP/ISP/ANE/Media, **Wave 12 EL2 Security** (TOCTOU-безопасный `ANS2` LBA-firewall + compacted virtual GPT, 64 MiB AEAD Vault `ASIWIN_EL2_VAULT`, DART DMA lockdown, 16 KiB `W^X`, персистентный CRB fTPM 2.0 `0x0F4000000`, Auth NVRAM `HVC 0xC6000040`, 4 MiB RAMOOPS Blackbox `HVC 0xC6000041`, Ed25519 A/B rollback `HVC 0xC6000042`) и **Wave 13 `FEAT_NV2`** (`HVC 0xC6000043` — вложенная виртуализация Hyper-V/VBS/WSL2 на M4).
2. **Нативный UEFI EDK2 (`AsiWinPkg`) + динамический ACPI (`asi-acpigen`)** — сборка на macOS через Homebrew LLVM за `~4.5 с`, **Quiet `RELEASE` EDK2 UEFI** (холодный старт `~14.5 с`), опциональный **UEFI Secure Boot** (`--secure-boot`, 4 MiB FD + `AuthVariableLib`), **Measured Boot** (`AsiWinTpm2ConfigDxe` + `Tcg2Dxe`), `AsiWinNvVarsDxe` (`ASINV02`, `512 KiB`, `HVC 0xC6000040`), `AsiWinBlackboxDxe` (`HVC 0xC6000041`), `AsiWinSmbiosDxe` (детерминированный UUIDv5) и `AppleVgicSelfTestDxe` (`53/53 PASS`).
3. **Немодифицированное ядро Windows 11 Pro ARM64 (`26300.9457`)** — нативные 4 KiB страницы EL1/EL0, защита обновлений (`harden_windows_update.ps1` + `AsiWinBootGuard`), переключение профилей (`asiwin_profile_switch.ps1`: Profile A `gaming_wx` ↔ Profile B `security_nv2`) и сервис валидации `AsiWinHealthSvc`.
4. **Драйверный и графический стек ARM64:**
   - **10 in-repo WDK-драйверов (`/W4 /WX`, DCH ARM64):** `AppleAns 1.0.0.13`, `ApplePower 1.0.0.27`, `AppleWlanBt 1.0.0.36`, `AppleBt 1.0.0.25`, `AppleAudio 1.0.0.33`, `AppleInput 1.0.0.19` (+ `AsiKbdBacklight`), `AppleAgx 1.0.0.14`, `AppleMedia 1.0.0.8` (+ `AppleMediaMft`), `AppleCamera 1.0.0.18`, `AppleAne 1.0.0.9`.
   - **3 живых Borealis/Glass драйвера на M4 ([patches/glass/](../patches/glass/)):** `AppleAgxWddm 0.1.895.14` (патч `0.1.895.13`, WDDM 3D + DCP 10-bit P3), `AppleAne 2.0.7.2` (MCDM NPU 0 в Диспетчере задач), `AppleIsp 1.0.0.22` (12MP Center Stage ISP17).
   - **8 пользовательских Mesa UMD ([patches/mesa/](../patches/mesa/)):** `vulkan_asahi.dll` / `vulkan_asahi_ec.dll` (Honeykrisp Vulkan 1.4), `AuroraD3D11` (ARM64X / `_arm64` / `_ec`), `AuroraD3D12` (ARM64X / `_arm64` / `_ec`).

---

## 2. Текущая матрица верификации на реальном железе и профили SoC

### 2.1 Живая верификация: Apple M4 (`Mac16,13` / `T8132`) и Apple M2 (`Mac14,2` / `T8112`)

| Подсистема | Apple M4 (`Mac16,13` / `T8132`, 10c `6E+4P`) | Apple M2 (`Mac14,2` / `T8112`, 8c `4E+4P`) | Статус |
|---|---|---|---|
| **EL2 гипервизор + UEFI + ACPI** | **Live-Verified:** 10 ядер, Quiet `RELEASE` UEFI (`~14.5 с`), Direct ICC (`0x03cf13bf`), `ASIBOOT0` / `stage1.macho` | **Live-Verified:** 8 ядер, `15.2 GiB` RAM, `vGICv3` (`53/53 PASS`), постоянная установка на NVMe | **LIVE PASS** |
| **3D GPU & Дисплей** | **Live-Verified:** `AppleAgxWddm 0.1.895.14` + 8 Mesa UMD (`Vulkan 1.4` / `D3D11` / `D3D12` ARM64X), 2880×1864@60Hz 10-bit P3, Pure-UMA VRAM, Dota 2 / Hello Neighbor / WinUI `80/80` | **Live-Verified (2D/3D bring-up):** 2560×1664 Retina `AppleAgx 1.0.0.14` KMDOD + порт `AppleAgxWddm` G14G | **LIVE PASS (M4)** |
| **NPU (Apple Neural Engine)** | **Live-Verified:** `AppleAne 2.0.7.2` (Glass MCDM **NPU 0**, H16 38 TOPS) + in-repo `AppleAne 1.0.0.9` | **Live-Verified (Phase 1):** `AppleAne 1.0.0.9` (`ACPI\APN08112`, H14 15.8 TOPS, `Problem=0`) | **LIVE PASS** |
| **Внутренний NVMe (`ANS2`)** | **Live-Verified:** `AppleAns 1.0.0.13` (Split-BAR `NVME_T8132` + SARTv4 + IOQ workaround) | **Live-Verified:** `AppleAns 1.0.0.13` (Unified BAR + SARTv3 + RTKit v12, 4Kn SSD) | **LIVE PASS** |
| **Камера (ISP)** | **Live-Verified:** `AppleIsp 1.0.0.22` (12MP IMX958 ISP17, живое цветное видео) + in-repo `AppleCamera 1.0.0.18` | **Live-Verified (probe):** `AppleCamera 1.0.0.18` (`ACPI\APC08112`, `Problem=0`) | **LIVE PASS (M4)** |
| **Аудио и микрофон** | **Live-Verified:** `AppleAudio 1.0.0.33` (динамики с Q31 DSP, 3.5 мм `CS42L84`, AOP DMIC) | **Live-Verified:** `AppleAudio 1.0.0.33` (4× `SN012776` Q31 DSP, `CS42L84`, 3-mic AOP) | **LIVE PASS** |
| **Wi-Fi 6/6E & Bluetooth 5.3** | **Live-Verified:** `AppleWlanBt 1.0.0.36` (BCM4388 Wi-Fi 6E) + `AppleBt 1.0.0.25` (standalone BTHX) | **Live-Verified:** `AppleWlanBt 1.0.0.36` (BCM4387 Wi-Fi 6) + `AppleBt 1.0.0.25` (BTHX A2DP) | **LIVE PASS** |
| **Клавиатура, трекпад, подсветка** | **Live-Verified:** `AppleInput 1.0.0.19` (MTP + Force Touch PTP) + `AsiKbdBacklight` OSD/слайдер | **Live-Verified:** `AppleInput 1.0.0.19` + `AsiKbdBacklight` + Caps LED | **LIVE PASS** |
| **Питание, CPPC v3, Power-Off** | **Live-Verified:** `ApplePower 1.0.0.27` (ACPI CPPC v3 `0x0F4009000`, AC/DC батарея, чистый PMU power-off & restart) | **Live-Verified:** `ApplePower 1.0.0.27` (`0.60–3.49 GHz`, S0ix, MagSafe LED, SMC) | **LIVE PASS** |
| **Аппаратное медиа** | **Live-Verified:** `AppleMedia 1.0.0.8` + `AppleMediaMft.dll` (AVD/AVE/AJP/APR + COM MFT) | **Live-Verified:** `AppleMedia 1.0.0.8` + `AppleMediaMft.dll` (`ACPI\APM08112`, `Problem=0`) | **LIVE PASS** |
| **Wave 12 Безопасность EL2** | Реализовано и протестировано (`7` сьютов `hypervisor/el2_security/*` + `evil_guest_test`, `verify_specs` 23/23); многоцикловой BitLocker/A-B soak в очереди | Совместимая архитектура (Vault, ANS2 firewall, DART, fTPM, Auth NVRAM, RAMOOPS) | **HOST PASS / LIVE SOAK** |
| **Wave 13 `FEAT_NV2` (Nested EL2)** | **Live Boot Verified** (`HVC 0xC6000043`, Profile B `security_nv2`, `VNCR_EL2` + Shadow S2 + `ICH_LR` mux); WSL2/VBS soak + WHQL для HVCI впереди | Неприменимо для `FEAT_NV2` (M2 остаётся на Profile A Thin-EL2 `W^X`) | **LIVE BOOT (M4)** |

### 2.2 Поддерживаемые профили SoC (`acpi/src/profiles.c` и `firmware/build_uefi.sh`)

| Профиль `asi-acpigen` | Платформа / SoC | Ядра и кластеры | PA / DRAM Base | vGIC (`GICD` / `GICR`) | Статус верификации |
|---|---|---|---|---|---|
| **`t8132-10c`** | **Apple M4 (`Mac16,13` / `T8132`)** | 10 (`6E + 4P`) | 42-bit / `0x10000000000` | `0x5000000000` / `0x5100000000` | **Live Bare-Metal Wave 11–13 PASS** |
| **`t8112-8c`** | **Apple M2 (`Mac14,2` / `T8112`)** | 8 (`4E + 4P`) | 36-bit / `0x800000000` | `0xF0000000` / `0xF1000000` | **Live Bare-Metal Permanent Install PASS** |
| `t6041-16c` | M4 Max 16c (`Mac16,5` / `T6041`) | 16 (`4E + 6P + 6P`) | 42-bit / `0x10000000000` | `0x5000000000` / `0x5100000000` | Live IODT (`830/830`) + QEMU + `ASIBOOT0` PASS |
| `t6041-14c` | M4 Max 14c (`T6041` binned) | 14 (`4E + 5P + 5P`) | 42-bit / `0x10000000000` | `0x5000000000` / `0x5100000000` | ACPI + `iasl -d` PASS |
| `t6040` *(EDK2/DSDT)* | M4 Pro 14c (`T6040`) | 14 (`4E + 5P + 5P`) | 42-bit / `0x10000000000` | `0x5000000000` / `0x5100000000` | `DsdtT6040.asl` + `build_uefi.sh --soc t6040` PASS |
| `t6021-12c` | M2 Max (`T6021`) | 12 (`4E + 4P + 4P`) | 42-bit / `0x10000000000` | `0x5000000000` / `0x5100000000` | ACPI + `iasl -d` PASS |
| `t8103-8c` | M1 (`J313` / `T8103`) | 8 (`4E + 4P`) | 36-bit / `0x800000000` | `0xF0000000` / `0xF1000000` | ACPI + Watari QEMU PASS |
| `qemu-m4max` | QEMU M4 Max (`1 TB` + `AICv3`) | 16 (`4E + 6P + 6P`) | 42-bit / `0x10000000000` | `0x5000000000` / `0x5100000000` | `qemu-watari` + `tcg-el2` PASS |

---

## 3. Полное оглавление документации (`docs/` и ключевые спецификации)

### 3.1 Основные руководства (русский язык, актуально для `HEAD f107c09`)

| Документ | Содержание |
|---|---|
| [ARCHITECTURE.md](ARCHITECTURE.md) | Сквозная архитектура M4 (`T8132`) + M2 (`T8112`) + M4 Max (`T6041`): EL2-гипервизор, Quiet `RELEASE` EDK2 UEFI (`14.5 с`), 10 in-repo WDK + 3 Borealis/Glass драйвера + 8 Mesa UMD, Wave 12 безопасность EL2 (ANS2 LBA-firewall, Vault, DART, `W^X`, fTPM, Secure Boot, Auth NVRAM `0xC6000040`, RAMOOPS `0xC6000041`, Ed25519 A/B `0xC6000042`) и Wave 13 `FEAT_NV2` (`0xC6000043`). |
| [DRIVERS_AND_PERFORMANCE.md](DRIVERS_AND_PERFORMANCE.md) | Полный справочник **10 in-repo WDK-драйверов**, **3 живых Borealis/Glass драйверов M4** (`AppleAgxWddm`, `AppleAne 2.0.7.2`, `AppleIsp 1.0.0.22`), **8 Mesa UMD** (`vulkan_asahi`, `AuroraD3D11`, `AuroraD3D12` ARM64X), `AsiKbdBacklight`, `firmware-pack` и оптимизации Wave 11 (Pure-UMA VRAM, 66× ускорение GPU submit, CPPC v3). |
| [INSTALL_AND_DUALBOOT_GUIDE.md](INSTALL_AND_DUALBOOT_GUIDE.md) | Полное руководство по сборке и установке на **M4 и M2**: 6-шаговый мастер `AsiWin Installer` (Profile A `gaming_wx` / Profile B `security_nv2` + unattended setup), защита macOS через EL2 ANS2 LBA-firewall, `ASIWIN_EL2_VAULT`, macOS 26/27 AEA stub + `AsiWin Recovery.app`, `AsiWinHealthSvc` и безопасный откат. |
| [ROADMAP_AND_PLAN.md](ROADMAP_AND_PLAN.md) | Завершённые вехи (M2 permanent install, M4 live boot, 3D GPU, NPU MCDM, HD Camera, AOP Mic, CPPC v3 & PMU power-off, Wave 12 EL2 security, Wave 13 `FEAT_NV2` live boot, Quiet `RELEASE` UEFI) и честный список оставшихся работ (WHQL/EV, Wave 12/13 soak, Ext DP 1.4 / USB4, M4 Pro/Max, M3). |
| [TESTING_AND_DIAGNOSTICS.md](TESTING_AND_DIAGNOSTICS.md) | Верификация и диагностика: SSOT `specs/platform_abi.json`, **23 проверки `verify_specs.py`**, **7 сьютов `hypervisor/el2_security/*`** + `evil_guest_test`, 4 MiB RAMOOPS blackbox (`HVC 0xC6000041`), `asiwin_diag_bundle.ps1`, `check_stack.py`, QEMU и живая диагностика RAM. |
| [ANTICHEAT_WHQL_AND_COMPATIBILITY.md](ANTICHEAT_WHQL_AND_COMPATIBILITY.md) | Совместимость приложений (Prism 24H2/25H2, `--tso`, SMBIOS UUIDv5), безопасность Windows Update (`harden_windows_update.ps1`, `asiwin_profile_switch.ps1`), Wave 12 Secure Boot/fTPM 2.0, Wave 13 `FEAT_NV2` (ограничение HVCI до WHQL) и 100% легальный путь к WHQL и Anti-Cheat. |
| [PROBLEMS_AND_SOLUTIONS.md](PROBLEMS_AND_SOLUTIONS.md) | Технический каталог реальных багов и post-mortem разборов при живом bring-up (30-bit FB, `iovad_init`, `RTKIT_EP_OSLOG`, `P_REBOOT`, `AppleAns` Code 10, `AppleInput` Code 31 / VHF / `0x75`). |
| [HIGH_ASSURANCE_SDD_SYSTEM.md](HIGH_ASSURANCE_SDD_SYSTEM.md) | Методология **HASE + SDD**: правила безопасности ядра (zero FPU, zero banned calls, Design by Contract), автоматизация проверок и конвейер верификации. |

### 3.2 Специализированные архитектурные документы, M4-руководство и журналы волн

| Документ | Содержание |
|---|---|
| [WAVE11_CHECKPOINT_AND_NEXT_WAVES_LEDGER.md](WAVE11_CHECKPOINT_AND_NEXT_WAVES_LEDGER.md) | Замороженный чекпоинт **Wave 11** и поэтапный регламент развёртывания **Wave 12–14** (`Stage 0 → Stage 6`), каноническая таблица HVC `0xC6000040..43`, биты `HV_WIN_FLAG_*` `28..34` и зафиксированные архитектурные решения. |
| [M4_FAMILY_REPOS_AND_BUILD_GUIDE.md](M4_FAMILY_REPOS_AND_BUILD_GUIDE.md) | Архитектурная дельта семейства **Apple M4 (`T8132` / `T6040` / `T6041`)** против M2 (`42-bit PA`, `AICv3`, `G16` AGX3, `SPTM/GL2`, `NVME_T8132`, `APCIE_T8132`, TB4/TB5) и реестр upstream-репозиториев. |
| [APPLE_NEURAL_ENGINE_NPU_ARCHITECTURE.md](APPLE_NEURAL_ENGINE_NPU_ARCHITECTURE.md) | Архитектура драйвера **Apple Neural Engine (NPU / `ANE0`)**: H13/H14/H16, тройной `DART-ANE`, PMGR DAG, `SPI 722`, `ComputeAccelerator` и безопасный режим `APPL8900`. |
| [HARDWARE_MEDIA_AVD_AVE_ARCHITECTURE.md](HARDWARE_MEDIA_AVD_AVE_ARCHITECTURE.md) | Архитектура аппаратного медиа-движка (**`AVD` / `AVE2` / `AJP` / `APR` / `MSR`**): `AppleMedia.sys` + `AppleMediaMft.dll` (`IMFTransform`), `SPI 718..721` и поддержка AV1 на M3/M4. |
| [SLEEP_MODERN_STANDBY_ARCHITECTURE.md](SLEEP_MODERN_STANDBY_ARCHITECTURE.md) | Архитектура **Modern Standby (`S0ix` / DRIPS)** и сна при закрытии крышки: `FADT` bit 21, `_LPI`, `PWRB`, `GED0` (`SPI 716`), `HVC 0xC6000037` и `SMC0` IRQ `502`/`999`. |
| [m9_architectural_feasibility_tso_sep_nv2.md](m9_architectural_feasibility_tso_sep_nv2.md) | Инженерный анализ границ **Hardware TSO (`AIDR_EL1`/`ACTLR_EL12`)**, **Touch ID / Apple SEP** (криптографическая граница vs персистентный fTPM 2.0) и **`FEAT_NV2` / Nested Hyper-V**. |
| [EXTERNAL_DP_PORT1_BRINGUP_PLAN.md](EXTERNAL_DP_PORT1_BRINGUP_PLAN.md) | План bring-up аппаратной яркости DCP и внешнего **DisplayPort 1.4 (`Port 1` `ATC1` + `DCPext`)**. |
| [REMAINING_HARDWARE_MASTER_PLAN.md](REMAINING_HARDWARE_MASTER_PLAN.md) | Мастер-план подсистем `M2 Air` vs `M4 Max` и матрица закрытия оставшихся аппаратных блоков. |
| [REMAINING_HW_SW_MATRIX.md](REMAINING_HW_SW_MATRIX.md) | Подробная матрица аппаратных и программных компонентов (версии драйверов, ACPI/PCI ID, ограничения). |
| [ASIWIN_SESSION_HANDOFF_WAVE32.md](ASIWIN_SESSION_HANDOFF_WAVE32.md) | Архивный handoff-срез этапа M2 Wave 32 / Block 2 (8 декабря 2026). |
| [M2_WIN11_MASTER_AUDIT_AND_ROADMAP.md](M2_WIN11_MASTER_AUDIT_AND_ROADMAP.md) | Архивный инженерный мастер-аудит раннего этапа M2 (6 декабря 2026). |
| [M2_FAILURE_FORECAST_FMEA.md](M2_FAILURE_FORECAST_FMEA.md) | Архивный FMEA-анализ топ-20 рисков M2, дерево отказов и Playbook восстановления. |

### 3.3 Связанные спецификации и руководства вне `docs/`

- [firmware/AsiWinPkg/SecureBoot/README.md](../firmware/AsiWinPkg/SecureBoot/README.md) — **UEFI Secure Boot**, **Measured Boot (`AsiWinTpm2ConfigDxe` + `Tcg2Dxe`)**, аутентифицированный NVRAM (`ASINV02`, `HVC 0xC6000040`) и `AsiWinBlackboxDxe` (`HVC 0xC6000041`).
- [installer/README.md](../installer/README.md) и [installer/RecoveryApp/README.md](../installer/RecoveryApp/README.md) — нативный SwiftUI установщик **AsiWin Installer** (6-шаговый мастер, Profile A/B, unattended setup) и нативное AppKit-приложение **AsiWin Recovery.app** для 1TR.
- [specs/platform_abi.json](../specs/platform_abi.json) и [specs/hardware_contracts.json](../specs/hardware_contracts.json) — машиночитаемые SSOT-контракты Platform ABI (HVC, `HV_WIN_FLAG_*`, `ASIBOOT0`, `ASIWIN_EL2_VAULT`, MMIO/SPI) и аппаратно-драйверных инвариантов, проверяемые [tools/verify_specs.py](../tools/verify_specs.py) (**23 проверки**).
- [specs/TEMPLATE_FEATURE_SPEC.md](../specs/TEMPLATE_FEATURE_SPEC.md) и [specs/unified_el2_sensor_aop_acpi.md](../specs/unified_el2_sensor_aop_acpi.md) — шаблон Spec-First спецификаций и контракт unified EL2 sensor/CPPC/AOP.
- [bringup/HARDWARE_SAFETY_RUNBOOK.md](../bringup/HARDWARE_SAFETY_RUNBOOK.md) — пошаговый протокол безопасности живого bring-up L0–L5.
- [hypervisor/reliability_audit_l4_m4.md](../hypervisor/reliability_audit_l4_m4.md) и [drivers/acpi_inf_consistency_report.md](../drivers/acpi_inf_consistency_report.md) — аудиты надёжности EL2 и согласованности ACPI ↔ INF ↔ BCD.
- Локальный манифест подписанных WDK-артефактов (не коммитится в git): `$W11_DEV/drivers-build/wdk-signed/wdk_build_manifest.json`.

---

## 4. Быстрые команды (Quick Reference)

```bash
# 1. Активировать окружение (подключает $W11_DEV и правильный PATH)
source tools/env.sh

# 2. Проверить все 23 контракта HASE/SDD + синхронизацию specs/platform_abi.json
python3 tools/verify_specs.py
python3 tools/gen_platform_abi.py --check

# 3. Прогнать все 7 сьютов безопасности EL2 Wave 12–13 + evil_guest_test
for s in ans_firewall vault dma_wx ftpm_bitlocker nvram_auth blackbox_ab nv2_nested tests; do
  make -C "hypervisor/el2_security/$s" test
done

# 4. Прогнать мастер-набор регрессии (Tier 1 + Tier 2)
.venv/bin/python tools/check_stack.py

# 5. Собрать Quiet RELEASE EDK2 UEFI для M4 (T8132) с Measured Boot + Secure Boot
./firmware/build_uefi.sh --soc t8132 --hvc --quiet --secure-boot RELEASE

# 6. Упаковать и проверить автономный ASIBOOT0 образ (Profile A: gaming_wx)
.venv/bin/python hypervisor/pack_boot_bin.py --help

# 7. Живая read-only инспекция на tethered M2 Air
.venv/bin/python bringup/m2_win_inspect.py --no-fb
```

---

## 5. Строгие правила аппаратной безопасности (Zero-Data-Loss)

> [!CAUTION]
> Нарушение любого из правил ниже способно повредить пользовательский том macOS, NVRAM или PMU. Все скрипты в `bringup/`, `installer/` и `hypervisor/el2_security/` принудительно проверяют эти инварианты на уровне кода.

1. **Аппаратная и программная неприкосновенность macOS APFS и `ASIWIN_EL2_VAULT`:**
   - В Wave 12 EL2-гипервизор включает **TOCTOU-безопасный `ANS2` LBA-firewall** (`HV_WIN_FLAG_ANS_LBA_FIREWALL`) с **compacted virtual GPT** и **DART DMA lockdown** (`HV_WIN_FLAG_DMA_DART_LOCKDOWN`), физически блокируя гостевой Windows любой доступ (read/write/TRIM/DMA) к разделам macOS APFS, ISC, Recovery и 64 MiB `ASIWIN_EL2_VAULT`.
   - Перед любыми операциями с разделами на реальном Mac обязательны: бэкап Time Machine, проверенный FileVault Recovery Key и второй Mac для DFU **Revive** (никогда не **Restore**!).
2. **Жёсткий запрет на импорт `m1n1.setup` и `m1n1.hw.pmu` в любых Python-инструментах** (принудительно проверяется `verify_specs.py` Check 12):
   - Импорт `m1n1.setup` вызывает `PMU(u).reset_panic_counter()` (запись по шине SPMI в PMU).
3. **Защита отладочного порта USB-C Порт 0 в tethered-режиме:**
   - `hv_win_xhci.c` удерживает `skip_mask |= 1u << tether_port`, а `verify_specs.py` Check 11 и Check 17 запрещают маппинг `usb-drd0`/`atc0` при активной USB-C отладке.
4. **Чистый shutdown контроллеров и PMU power-off:**
   - Перед перезагрузкой и выключением гипервизор выполняет quiesce контроллеров (`xHCI`, `MTP`, `ANS2`, `AGX`) и в автономном режиме корректно выполняет чистый PMU power-off (`MBSE="offw"`) / `wdt_reboot()`.
5. **Изоляция проприетарных бинарников и секретов:**
   - Все образы Windows, извлечённые прошивки Apple, сборки EDK2/m1n1/Glass/Mesa и приватные ключи хранятся строго вне git-репозитория (например, в `$W11_DEV` и `/tmp/asiwin-sb-keys/`).
