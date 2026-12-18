# Дорожная карта и план развития проекта (`ROADMAP_AND_PLAN`)

Документ фиксирует фактически завершённые и подтверждённые на реальном кремнии вехи проекта **AsiWin** по состоянию на **`HEAD f107c09` (декабрь 2026, Wave 11–13)**, а также честный список оставшихся инженерных задач и аппаратных ограничений.

> [!NOTE]
> Поэтапный регламент живого развёртывания Wave 12–14 (`Stage 0 → Stage 6`) и замороженные SHA-чекпоинты зафиксированы в [WAVE11_CHECKPOINT_AND_NEXT_WAVES_LEDGER.md](WAVE11_CHECKPOINT_AND_NEXT_WAVES_LEDGER.md). По совместимости приложений, `FEAT_NV2`, HVCI и легальному пути к WHQL/Anti-Cheat см. [ANTICHEAT_WHQL_AND_COMPATIBILITY.md](ANTICHEAT_WHQL_AND_COMPATIBILITY.md).

---

## 1. Завершённые и подтверждённые вехи (Completed Milestones)

### 1.1 Постоянная bare-metal установка Windows 11 Pro ARM64 на Apple M2 (`Mac14,2` / `T8112`) ✅
- Полная постоянная установка немодифицированной Windows 11 Pro ARM64 (`26300.9457`) на внутренний 4Kn Apple ANS2 NVMe SSD (`WINESP` + `WIN11`) рядом с нетронутой `Macintosh HD`.
- **8 ядер (`4E+4P`)**, **`15.2 GiB` доступной RAM**, `vGICv3` (`53/53 PASS`), автономная загрузка `ASIBOOT0`, живой USB-C VLink (`AsiWinAgent`), динамический `ApplePower` CPPC (`0.60–3.49 ГГц`), 4 динамика `SN012776` с Q31 DSP + 3.5 мм `CS42L84` + 3-mic AOP, Wi-Fi 6 (`AppleWlanBt`) + Bluetooth 5.3 (`AppleBt`), клавиатура/трекпад (`AppleInput`) + подсветка, `AppleMedia` + `AppleAne` + `AppleCamera`.

### 1.2 Живая bare-metal загрузка и ежедневный стек на Apple M4 (`Mac16,13` / `T8132` / `J715`) ✅
- Пройден полный bare-metal bring-up на **MacBook Air 15" M4 (`T8132`, 10 ядер `6E+4P`, 10-core `G16G` GPU, `42-bit PA`, `AICv3`)**.
- Заработала zero-trap оптимизация **`vGIC` Direct ICC (`HV_WIN_FLAG_VGIC_DIRECT_ICC`, бит 25, `0x03cf13bf`)** поверх аппаратных `ICH_LR0..7_EL2` M4.
- Реализована сборка **Quiet `RELEASE` EDK2 UEFI** (`firmware/build_uefi.sh --quiet RELEASE`) с холодным стартом до рабочего стола за **`~14.5 с`**.

### 1.3 Аппаратный 3D GPU (`Vulkan 1.4` / `D3D11` / `D3D12` ARM64X) и 10-bit Display P3 ✅
- Живой 3D-рендер на M4 (`G16G`) через **`AppleAgxWddm 0.1.895.14`** (патч `0.1.895.13`) + `AppleDisplay` (10-bit P3 `2880×1864@60Hz`, плавная яркость) + **8 пользовательских Mesa UMD** (`vulkan_asahi` / `_ec`, `AuroraD3D11` ARM64X, `AuroraD3D12` ARM64X).
- Выполнены оптимизации **Wave 11**: гигиена Pure-UMA VRAM бюджета (`+256 MiB` NonPaged RAM, устранение двойного учёта `~14.5 GiB` в играх), **66× ускорение пути GPU submit**, устранение `100%` 40 мс `ActiveScanout` таймаутов и кросс-VM ping-pong scrubs.
- Подтверждено на живом M4: **Dota 2** (3D + попадания в shader cache), **Hello Neighbor** (без тиринга), **WinUI tray hover `80/80 MATCH`**, **VK Video** без чёрного экрана.

### 1.4 NPU MCDM, HD-камера, AOP-микрофон, медиа, CPPC v3 и чистый PMU Power-Off ✅
- **NPU MCDM:** `AppleAne 2.0.7.2` (Glass MCDM **NPU 0** в Диспетчере задач Windows, H16 38 TOPS, реальные рабочие нагрузки `ane-test.exe`) + in-repo `AppleAne 1.0.0.9`.
- **HD-камера:** `AppleIsp 1.0.0.22` (12MP IMX958 ISP17 живое цветное видео на M4) + in-repo `AppleCamera 1.0.0.18`.
- **Звук и AOP-микрофон:** `AppleAudio 1.0.0.33` (динамики с Q31 DSP, 3.5 мм `CS42L84`, 3-mic AOP DMIC).
- **Клавиатура и подсветка:** `AppleInput 1.0.0.19` + нативная tray/OSD утилита **`AsiKbdBacklight`**.
- **Сеть и медиа:** `AppleWlanBt 1.0.0.36` (Wi-Fi 6/6E) + `AppleBt 1.0.0.25` (standalone BTHX) + `AppleMedia 1.0.0.8` (`AppleMediaMft.dll`).
- **CPPC v3 и питание:** `ApplePower 1.0.0.27` с ACPI 6.5 CPPC v3 (`0x0F4009000`), координацией `SENR` (`0x0F4008000`), живыми AC/DC обновлениями батареи и **чистым PMU power-off & restart**.

### 1.5 Wave 12 — Безопасность на границе EL2 и Measured/Secure Boot (реализовано и верифицировано на хосте) ✅
- Единый SSOT **[specs/platform_abi.json](../specs/platform_abi.json)** + генератор `tools/gen_platform_abi.py` + **23 проверки** `tools/verify_specs.py` (включая устранение коллизии `0xC6000039` ↔ `0xC6000040`).
- Реализованы и протестированы все **7 модулей `hypervisor/el2_security/*`** + сквозной adversarial-сьют `evil_guest_test.c`:
  - TOCTOU-безопасный **`ANS2` LBA-firewall + compacted virtual GPT** (`BIT(32)`) + SART guest-RAM clamp;
  - **64 MiB AEAD Vault** (`ASIWIN_EL2_VAULT`, `ChaCha20-Poly1305` + `HKDF-SHA256`, A/B ping-pong);
  - **DART-T8020/T8110 DMA lockdown** для USB/PCIe (`BIT(33)`) и **16 KiB Thin-EL2 `W^X`** (`BIT(28)`);
  - **Персистентный CRB fTPM 2.0** (`0x0F4000000`, HMAC-SHA256-DRBG, запечатанный в Vault) + **UEFI Measured Boot / Opt-in Secure Boot** (`--secure-boot` 4 MiB FD, `AsiWinTpm2ConfigDxe`, `Tcg2Dxe`, `AuthVariableLib`) + **Authenticated NVRAM (`HVC 0xC6000040`, `ASINV02`)**;
  - **4 MiB RAMOOPS crash-only blackbox (`HVC 0xC6000041`)** + `AsiWinBlackboxDxe` + `asiwin_diag_bundle.ps1`;
  - **RFC 8032 Ed25519 `ASISIG00` + 3-strike WDT A/B rollback (`HVC 0xC6000042`)** + `AsiWinHealthSvc.ps1`.

### 1.6 Wave 13 — Apple M4 `FEAT_NV2` (Live Boot Verified) ✅
- Реализована и **подтверждена живой загрузкой на M4 (`T8132`)** вложенная виртуализация **`FEAT_NV2`** (`HVC 0xC6000043`, `BIT(29)` `NV2_NESTED` | `BIT(30)` `NV2_VBS`, `VNCR_EL2`, 4 KiB-over-16 KiB Shadow Stage-2 с жёсткой резервацией `VMID 0` за AGX UAT TLBI, аппаратное мультиплексирование `vICH_LR*` → `ICH_LR0..7_EL2`).

### 1.7 Унифицированный установщик, macOS 26/27 AEA Stub и `AsiWin Recovery.app` ✅
- 6-шаговый SwiftUI мастер **`AsiWin Installer`** с выбором **Profile A (`gaming_wx`) / Profile B (`security_nv2`)** и учётной записи Windows ДО установки, zero-error unattended setup, автоматическим созданием `ASIWIN_EL2_VAULT`, сборщиком 6.0 GB macOS 26/27 AEA stub (`tools/boot_entry/macos26_stub_builder.py`), нативным AppKit приложением **`AsiWin Recovery.app`** для 1TR и безопасным возвратом `ASIWIN_TMP` после `AsiWinHealthSvc`.

---

## 2. Честный список оставшихся работ (Remaining Work)

```mermaid
flowchart LR
    R1["1. Wave 12/13 Multi-Reboot Soak<br/>BitLocker 5x · A/B 3-Strike · WSL2"] --> R2["2. WHQL / EV Attestation Signing<br/>testsigning=off · HVCI · Anti-Cheats"]
    R2 --> R3["3. Ext DP 1.4 (DCPext) & USB4/TB<br/>Внешние 4K/6K мониторы · TB4/TB5"]
    R3 --> R4["4. M4 Pro / M4 Max Live Bring-Up<br/>T6040 · T6041 (16c + G16X + Dual Fan)"]
    R4 --> R5["5. Apple M3 Family<br/>T8122 · T6030 · T6031"]
```

| Приоритет | Направление | Текущая граница готовности | Что нужно завершить |
|---|---|---|---|
| **P0** | **Wave 12 / Wave 13 Multi-Reboot Live Soak на M4** | Все модули собраны и прошли host/adversarial-тесты (`7` сьютов + `evil_guest_test`), `FEAT_NV2` прошёл live boot на M4 | Провести длительные многоцикловые прогоны на живом M4: **BitLocker 5× подряд cold reboots** с `ASIWIN_EL2_VAULT` и тестом tamper-восстановления; **A/B 3-strike auto-rollback** намеренно сломанного `Slot B → Slot A` + сбор `asiwin-diag-report.zip`; **длительный WSL2 / Hyper-V / VBS soak** в Profile B и обратный переключённый замер FPS в Profile A. |
| **P0** | **Официальная подпись WHQL / EV Attestation (`testsigning=off`)** | Все 10 WDK-драйверов + `AppleAgxWddm` (с `/RELEASE` PE checksum) готовы к DCH/WHQL-аудиту (`prepare_whql_submission.py --audit`) | После публичного open-source релиза оформить Open-Source EV / Microsoft Hardware Dev Center Attestation Signing. Это разблокирует **HVCI / Core Isolation (`vsmlaunchtype=auto`)** в Profile B и **kernel-level античиты** (Epic EOS ARM64 / BattlEye ARM64) с `testsigning=off`. |
| **P1** | **Внешние мониторы DisplayPort 1.4 (`DCPext` + `ATC1`) и USB4 / Thunderbolt** | Встроенная панель DCP 10-bit P3 и USB-C DWC3 xHCI работают; для `ATC1`/`DCPext` подготовлен архитектурный план ([EXTERNAL_DP_PORT1_BRINGUP_PLAN.md](EXTERNAL_DP_PORT1_BRINGUP_PLAN.md)) | Завершить живой bring-up `ATC-PHY` DisplayPort 1.4 Alt-Mode + `DCPext` (внешние мониторы по USB-C / HDMI на Pro/Max) и исследовать стек Apple ACIO / USB4 / Thunderbolt 4–5 PCIe tunneling. |
| **P1** | **Живой bare-metal bring-up M4 Pro (`T6040`) и M4 Max (`T6041`)** | `T6041` (`Mac16,5`): живой IODT (`830/830`), `ASI_WIN_EFI-t6041-hvc.fd`, `ASIBOOT0`, QEMU `16c`; `T6040`: `DsdtT6040.asl` + `build_uefi.sh --soc t6040` | Провести живую bare-metal верификацию на реальных MacBook Pro / Mac Studio с `T6040`/`T6041`: 3-кластерный `PEP0` CPPC, двухвентиляторный PID (`SMC0`, fail-safe max-RPM `≥ 95 °C`), 6-динамиковая акустика, GPU `G16S`/`G16X`, `SDXC GL9755` и TB5 порты. |
| **P2** | **Семейство Apple M3 (`T8122` / `T6030` / `T6031`)** | Базовая поддержка в upstream `m1n1`/Mesa и драйверных таблицах | Добавить выделенные профили ACPI/DSDT/EDK2 и провести живой bare-metal bring-up на железе M3 / M3 Pro / M3 Max (`G15`). |
| **Постоянное аппаратное ограничение** | **Touch ID / Apple SEP Biometrics** | Заблокировано на уровне кремния (фабричная пара сенсора с SEP UID, закрытый протокол SEPOS) | **Не планируется и невозможно без сотрудничества Apple + Microsoft.** Официальная нативная замена — **Windows Hello PIN / Passkey** поверх персистентного EL2 CRB fTPM 2.0 (`ASIWIN_EL2_VAULT`), при этом механическое нажатие кнопки Touch ID поддерживается через SMC как Power/Wake (см. [m9_architectural_feasibility_tso_sep_nv2.md](m9_architectural_feasibility_tso_sep_nv2.md)). |
