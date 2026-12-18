# Совместимость приложений, безопасность Windows Update и официальный путь к Anti-Cheat / WHQL

Документ даёт честный инженерный разбор практических вопросов ежедневной эксплуатации нативной **Windows 11 Pro ARM64 на Apple Silicon (`M4` / `M2` · `HEAD f107c09`, Wave 11–13)**:
1. Какие x86/x64 и ARM64 приложения работают нативно и через **Prism**, зачем нужен аппаратный **Apple TSO (`--tso`)**, как защищена активация Windows через **SMBIOS UUIDv5**, как устроены **Wave 13 `FEAT_NV2` (Hyper-V / WSL2 / VBS)** на M4 и какие драйверы ядра несовместимы.
2. Насколько безопасны **Windows Update** и какие именно механизмы защиты (`harden_windows_update.ps1`, `asiwin_profile_switch.ps1`, `AsiWinBootGuard`, Wave 12 EL2-изоляция) защищают загрузку и `Macintosh HD`.
3. Как устроен **100% легальный, официально поддерживаемый Microsoft и издателями путь** к запуску игр с kernel-level Anti-Cheat (**Fortnite / Easy Anti-Cheat / BattlEye**) и **HVCI** — **без каких-либо обходов, спуфинга или взлома**.

---

## 1. Совместимость приложений на Windows 11 ARM64 (Apple Silicon)

### 1.1 Возможности транслятора Windows 11 24H2/25H2 **Prism** и аппаратные расширения ARM64

Начиная с Windows 11 24H2/25H2, Microsoft заменила старый эмулятор x64 на **Prism** — JIT-транслятор нового поколения, который активно опирается на аппаратные расширения ARMv8.2–v8.5/v9.2.

В нашем EL2-гипервизоре (`src/hv/hv_win_vgic.c` в [asiwin-el2-hypervisor.patch](../patches/m1n1/asiwin-el2-hypervisor.patch)) регистры идентификации CPU (`ID_AA64ISAR0_EL1`, `ID_AA64ISAR1_EL1`, `ID_AA64MMFR0_EL1`, `ID_AA64MMFR1_EL1`, `ID_AA64MMFR2_EL1`) **пробрасываются в Windows 1:1 напрямую с железа Apple Silicon** (маскируются только несовместимые с ядром Windows `PMUVer=0` в `ID_AA64DFR0_EL1` и `SME`/`MTE` в `ID_AA64PFR1_EL1`, а `GIC=1` объявляется в `ID_AA64PFR0_EL1`).

| Расширение ARM64 | Регистр (`hv_win_vgic.c` — 1:1 passthrough) | Что ускоряет в Windows 11 Prism | Статус на Apple Silicon (`M1`–`M4`) |
|---|---|---|---|
| **`FEAT_FlagM` / `FEAT_FlagM2`** | `ID_AA64ISAR0_EL1.TS` | Аппаратная эмуляция x86-флагов `CF`/`OF`/`PF`/`ZF` (`CFINV`, `RMIF`, `SETF8`, `SETF16`, `AXFLAG`, `XAFLAG`) | **Аппаратно есть, проброшено 1:1** |
| **`FEAT_FRINTTS`** | `ID_AA64ISAR1_EL1.FRINTTS` | Точное x86-округление float→int32/int64 (`FRINT32Z`, `FRINT64Z`) с насыщением | **Аппаратно есть, проброшено 1:1** |
| **`FEAT_JSCVT`** | `ID_AA64ISAR1_EL1.JSCVT` | Инструкция `FJCVTZS` для быстрого преобразования `double -> int32` (JS-движки, JIT) | **Аппаратно есть, проброшено 1:1** |
| **`FEAT_LRCPC` / `FEAT_LRCPC2`** | `ID_AA64ISAR1_EL1.LRCPC` | Лёгкие load-acquire / store-release (`LDAPUR`, `STLUR`) для модели памяти x86 без тяжёлых `DMB ISH` | **Аппаратно есть, проброшено 1:1** |
| **`FEAT_LSE`** | `ID_AA64ISAR0_EL1.Atomic` | Однотактовые атомарные инструкции (`CAS`, `LDADD`, `SWP`) для `LOCK CMPXCHG` / `LOCK XADD` | **Аппаратно есть, проброшено 1:1** |
| **Prism AVX / AVX2 / FMA / BMI / BMI2 / F16C** | Векторизация Prism поверх 128-bit **NEON** (в 24H2/25H2) | Запуск современных x64-приложений и игр, требующих AVX2/FMA | **Работает в Prism 24H2/25H2** (AVX-512 не поддерживается) |

**Практический вывод по производительности:**
- **Нативный ARM64-софт** (VS Code, Visual Studio, Chrome/Edge/Firefox, Office/365, Blender ARM64, Python, Rust, LLVM, 7-Zip, VLC, Telegram, Photoshop/Lightroom ARM64) работает на **95–100% нативного IPC Apple Silicon**.
- **Игры и x64-софт через Prism + 8 Mesa UMD ARM64X (`vulkan_asahi_ec`, `AuroraD3D11_ec`, `AuroraD3D12_ec`):** на живом M4 (`T8132`) уже работают аппаратно ускоренные 3D-игры (**Dota 2**, **Hello Neighbor**, библиотека Steam без kernel-античита).

---

### 1.2 Аппаратный Apple TSO (`ACTLR_EL1.TSO_EN`) vs Windows Prism и флаг `--tso`

- **На M1 / M2 / M3 (`T8103`, `T8112`, `T6021` и т. д.):** опциональный флаг **`--tso`** (`HV_WIN_FLAG_TSO = 1 << 6`, `0x40`) включает глобальный аппаратный TSO для редких старых многопоточных x64-приложений с гонками памяти. По умолчанию выключен, т.к. глобальный TSO снижает нативный ARM64 IPC на **5–10%**, а Windows Prism не умеет переключать `ACTLR_EL1.TSO_EN` потоково.
- **На M4 (`T8132` / `T6040` / `T6041`):** `apple_sysregs_unlocked == false`, поэтому гипервизор безопасно пропускает включение HW TSO (подробный анализ — в [m9_architectural_feasibility_tso_sep_nv2.md](m9_architectural_feasibility_tso_sep_nv2.md)).

---

### 1.3 SMBIOS и детерминированная идентичность машины (`AsiWinSmbiosDxe`)

**[AsiWinSmbiosDxe.c](../firmware/AsiWinPkg/Drivers/AsiWinSmbiosDxe/AsiWinSmbiosDxe.c)** считывает аппаратный серийный номер конкретного Mac из Apple Device Tree и вычисляет **детерминированный UUIDv5**, сохраняя поля SMBIOS Type 0–3 (`Apple Inc.`, модель Mac, S/N, стабильный UUIDv5) на 100% неизменными между перезагрузками и обновлениями EDK2/EL2. Активация Windows 11 и аппаратные лицензии не сбрасываются.

---

### 1.4 Драйверы режима ядра x86 vs ARM64 и Wave 13 `FEAT_NV2` (Hyper-V / WSL2 / VBS)

> [!IMPORTANT]
> **Фундаментальное ограничение Windows on ARM:** Prism транслирует **только пользовательский режим (EL0 / Ring 3)**. Любой драйвер ядра (`.sys`, EL1 / Ring 0), собранный под x86/x64, **не загрузится** в ядре Windows 11 ARM64.

| Категория ПО | Что работает нативно на ARM64 | Ограничения / заметки Wave 13 |
|---|---|---|
| **VPN и сеть** | **WireGuard** ARM64 (`wintun.sys`), **Tailscale** ARM64, **OpenVPN 2.6+** ARM64, **Cloudflare WARP** ARM64, IKEv2/L2TP | Старые корпоративные VPN с x64-only TAP/NDIS `.sys` не загрузятся |
| **Системные утилиты** | **Sysinternals** ARM64, **PowerToys** ARM64, **WinDbg** ARM64, **7-Zip**, **Notepad++**, **Everything**, **`AsiKbdBacklight`** | Утилиты с x64 kernel-драйверами (`RTCore64.sys` и аналоги) несовместимы |
| **Виртуализация: Hyper-V, WSL2, Docker, VBS** | **На Apple M4 (`T8132`) в Profile B (`security_nv2`, Wave 13 `FEAT_NV2`, `HVC 0xC6000043`):** вложенная виртуализация `FEAT_NV2` прошла live boot на M4 и открывает путь к нативным **Hyper-V**, **WSL2** и **VBS** (длительный multi-reboot soak WSL2 в работе). В **Profile A (`gaming_wx`)** и на **M1/M2** работает **WSL1** и удалённые Docker-хосты. | **Критично по HVCI:** **Memory Integrity / HVCI (`vsmlaunchtype=auto`)** требует **WHQL/Attestation-подписи** драйверов (`testsigning=off`). Пока драйверы используют локальную тестовую подпись (`testsigning=on`), **HVCI обязан оставаться выключенным (`vsmlaunchtype=off`)**, иначе загрузочный `AppleAns.sys` вызовет `BSOD 0x7B`! |
| **Принтеры и USB-периферия** | Стандартные inbox-классы: USB Mass Storage, USB Audio (UAC 1/2), USB HID, UVC-вебкамеры, USB Ethernet (CDC-ECM/NCM), IPP/Mopria-принтеры | Устройства с проприетарными x64-only `.sys` драйверами |

---

## 2. Безопасность обновлений Windows Update и двухпрофильный BootGuard

Наш стек запускает **полностью немодифицированное ядро Windows 11 ARM64**, поэтому ежемесячные накопительные обновления (LCU), Microsoft Defender, `.NET` и Store работают штатно. Для защиты от регрессий Windows Update в Wave 12–13 используется **двухпрофильный** [`tools/wdk_build/harden_windows_update.ps1`](../tools/wdk_build/harden_windows_update.ps1) и переключатель [`tools/wdk_build/asiwin_profile_switch.ps1`](../tools/wdk_build/asiwin_profile_switch.ps1):

| Сценарий | Profile A — `GamingThinEL2` (`gaming_wx`, по умолчанию) | Profile B — `SecurityDevNV2` (`security_nv2`, M4 `FEAT_NV2`) |
|---|---|---|
| **`hypervisorlaunchtype`** | Жёстко `off` (`EnforceHypervisorOff=1`, sweep BCD-элементов `250000f0`/`250000f4` независимо от языка Windows) | Сохраняет `auto` для нативных Hyper-V / WSL2 (`EnforceHypervisorOff=0`) |
| **`vsmlaunchtype` и HVCI** | Жёстко `off`, `EnableVirtualizationBasedSecurity=0`, `HVCI=0` | `vsmlaunchtype=auto` **ТОЛЬКО с `-WhqlSigned`**; при `testsigning=on` принудительно держит `vsmlaunchtype=off` и `HVCI=0` (защита от `0x7B` на `AppleAns.sys`) |
| **Резервная запись BCD** | Контролируется `AsiWinBootGuard` | Автоматически создаёт и удерживает резервную запись **`{asiwin-thin-el2}`** (`hypervisorlaunchtype=off`, `vsmlaunchtype=off`) |
| **`testsigning` / `nointegritychecks`** | Сохраняет `on` до перехода на `-WhqlSigned` (после WHQL — выключает) | Сохраняет `on` до перехода на `-WhqlSigned` (после WHQL — выключает и разрешает HVCI) |
| **Безопасность BitLocker** | Ставит `PreventDeviceEncryption=1`, если не передан `-VaultVerified` (`ASIWIN_EL2_VAULT`) | То же + `asiwin_profile_switch.ps1` приостанавливает BitLocker на 1 ребут при смене `win_flags` |
| **Изоляция macOS** | **Wave 12 EL2 `ANS2` LBA-firewall + compacted virtual GPT + DART DMA lockdown:** физическая блокировка записи/чтения `Macintosh HD`, ISC, Recovery и `ASIWIN_EL2_VAULT` на границе EL2 | Полностью идентичная аппаратная изоляция macOS + Vault + 3-strike Ed25519 A/B откат |

---

## 3. Нативные игры с Anti-Cheat (Fortnite / EAC / BattlEye / Vanguard) — 100% легальный официальный путь

> [!CAUTION]
> **Принципиальная инженерная позиция проекта:** мы **НИКОГДА** не реализуем, не используем и не документируем обходы античитов, спуфинг TPM/Secure Boot, патчи ядра (`PatchGuard`/`DSE bypass`) или скрытие гипервизора от систем безопасности. Единственный путь запуска соревновательных игр — **100% легальное выполнение всех официальных требований Microsoft и издателей игр**.

### 3.1 Что уже решено в Wave 11–13, а что ещё блокирует kernel-античиты (честный статус)

| Официальное требование | Статус на `HEAD f107c09` (Wave 11–13) | Комментарий |
|---|---|---|
| **1. Аппаратный 3D GPU (`Vulkan 1.4` / `D3D11` / `D3D12` ARM64X)** | **ГОТОВО И ПОДТВЕРЖДЕНО НА M4** | `AppleAgxWddm 0.1.895.14` (патч `0.1.895.13`) + **8 Mesa UMD** (`vulkan_asahi`, `AuroraD3D11`, `AuroraD3D12` ARM64X). **WARP больше не нужен:** Dota 2, Hello Neighbor, CS2 и игры Steam без kernel-античита работают аппаратно уже сегодня без WHQL/EV! |
| **2. Персистентный CRB fTPM 2.0 (`0x0F4000000`, `ACPI\MSFT0101`)** | **РЕАЛИЗОВАНО В WAVE 12 (живой 5× soak в очереди)** | Модуль `hypervisor/el2_security/ftpm_bitlocker/` с **NIST SP 800-90A HMAC-SHA256-DRBG**, запечатанный в 64 MiB **`ASIWIN_EL2_VAULT`** (ChaCha20-Poly1305 AEAD). Закрывает требования Windows 11, `tpm.msc`, BitLocker и Windows Hello PIN. *Честная оговорка:* программный EL2 fTPM не имеет заводского OEM EK CA сертификата Infineon/Qualcomm/Apple для удалённой аппаратной EK-аттестации. |
| **3. UEFI Secure Boot = ON + Measured Boot (`PCR 0/1/2/4/5/7`)** | **РЕАЛИЗОВАНО В WAVE 12 (живой soak в очереди)** | `./firmware/build_uefi.sh --soc t8132 --hvc --secure-boot` (4 MiB FD): `AsiWinTpm2ConfigDxe` + `Tcg2Dxe` + `OpensslLibCrypto` + `AuthVariableLib` + `SecureBootConfigDxe` + EL2 Authenticated NVRAM (**`HVC 0xC6000040`**, `ASINV02`, `512 KiB`, блокировка `EndOfDxe`). Поддерживает стандартные ключи Microsoft (`KEK 2011/2023`, `Windows Production PCA 2011`, `Windows UEFI CA 2023`) → `Confirm-SecureBootUEFI == True`. |
| **4. Microsoft WHQL / Attestation Signing (`testsigning=off`)** | **ГЛАВНЫЙ ОСТАВШИЙСЯ БАРЬЕР ДЛЯ KERNEL-АНТИЧИТОВ И HVCI** | Все **10 in-repo WDK-драйверов** (`AppleAns 1.0.0.13`, `ApplePower 1.0.0.27`, `AppleWlanBt 1.0.0.36`, `AppleBt 1.0.0.25`, `AppleAudio 1.0.0.33`, `AppleInput 1.0.0.19`, `AppleAgx 1.0.0.14`, `AppleMedia 1.0.0.8`, `AppleCamera 1.0.0.18`, `AppleAne 1.0.0.9`) и **`AppleAgxWddm 0.1.895.14`** (собрано с `/RELEASE` PE checksum) приведены к DCH/WHQL-совместимости (`prepare_whql_submission.py --audit --include-wddm`). Пока не получена встречная подпись Microsoft Partner Center (`testsigning=off`), **kernel-античиты и HVCI работать не будут**. |
| **5. Нативный ARM64 kernel-модуль античита от издателя** | **Зависит от издателя игры** | Даже после WHQL (`testsigning=off`) x64 `.sys` античиты физически не загрузятся в ARM64-ядро Windows. |

### 3.2 План перехода на WHQL / Attestation Signing (`testsigning=off`)
1. Публичный open-source релиз и оформление **Open-Source EV Code Signing Certificate** + учётной записи в **Microsoft Partner Center (Hardware Dev Center)**.
2. Упаковка DCH `.cab`-пакетов через [`tools/wdk_build/prepare_whql_submission.py`](../tools/wdk_build/prepare_whql_submission.py) (`InfVerif /w`, DDF, EV-подпись) для всех 10 in-repo WDK-драйверов + 3 Borealis/Glass драйверов (`AppleAgxWddm`, `AppleAne 2.0.7.2`, `AppleIsp 1.0.0.22`).
3. Отправка на **Microsoft Attestation Signing** (или полная HLK/WHQL сертификация) под Windows 11 ARM64.
4. Переключение на `bcdedit /set testsigning off` и `nointegritychecks off` — что одновременно разблокирует:
   - **DSE = ON** для официально поддерживаемых ARM64 kernel-античитов;
   - **HVCI / Memory Integrity (`vsmlaunchtype=auto`)** в Profile B (`security_nv2`, Wave 13 `FEAT_NV2`) на Apple M4.

### 3.3 Честная таблица совместимости игр и античитов

| Античит | Примеры игр | Статус ARM64 у издателя | Реальный статус на AsiWin (`HEAD f107c09`) |
|---|---|---|---|
| **Valve Anti-Cheat (VAC) и одиночные / кооп Steam-игры** | **Dota 2**, **CS2**, **Hello Neighbor**, Cyberpunk 2077, Baldur's Gate 3, The Witcher 3, Elden Ring (offline), инди | User-mode / без kernel `.sys` | **РАБОТАЕТ УЖЕ СЕЙЧАС НА M4 БЕЗ WHQL/EV** через `AppleAgxWddm 0.1.895.14` + 8 Mesa UMD (`vulkan_asahi`, `AuroraD3D11`, `AuroraD3D12` ARM64X) |
| **Easy Anti-Cheat (EOS ARM64)** | **Fortnite**, **Rust**, игры на EOS с включённым ARM64 SDK | Официальная поддержка **EOS ARM64** от Epic Games | **Заблокировано до WHQL (`testsigning=off`)**; после WHQL + Wave 12 Secure Boot/fTPM 2.0 — **реалистично и достижимо** |
| **BattlEye** | PUBG, Rainbow Six Siege, DayZ, Arma, Destiny 2 | Частично (зависит от включения ARM64 издателем конкретной игры) | **Заблокировано до WHQL (`testsigning=off`)**; далее зависит от наличия ARM64 `BEDaisy.sys` у конкретной игры |
| **Call of Duty Ricochet** | Warzone, MW3, Black Ops 6 | Только x64 (`randgrid.sys`) | **Невозможно**, пока Activision не выпустит ARM64 `randgrid.sys` |
| **Riot Vanguard** | Valorant, League of Legends | Строго x64 (`vgk.sys`) + жёсткие требования Secure Boot / TPM / HVCI | **Невозможно**, пока Riot Games не выпустит ARM64 `vgk.sys` (кроме того, HVCI потребует WHQL + Wave 13 `FEAT_NV2` + может проверять аппаратный OEM EK) |
