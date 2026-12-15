#!/usr/bin/env python3
r"""
Generate a validated ARM64 Windows 11 unattended installation answer file
(autounattend.xml) plus desktop serial beacon helper scripts and package them
into an ISO image (default: /Volumes/w11-dev/images/autounattend.iso).

Key hardening & zero-error OOBE invariants:
  - No deprecated <SkipMachineOOBE> / <SkipUserOOBE> elements (uses modern
    Hide* OOBE settings + specialize BypassNRO=1).
  - Strict SAM / NetBIOS account & computer-name validation:
      * Rejects reserved Windows account/device names (Administrator, Admin,
        Guest, DefaultAccount, WDAGUtilityAccount, SYSTEM, CON..LPT9, Default,
        Public, All Users, etc.), non-ASCII usernames, and username == computer_name.
  - Non-empty passwords encoded as UTF-16LE Base64 with Microsoft's 'Password'
    suffix convention and <PlainText>false</PlainText>.
  - Safe International-Core configuration: always sets InputLocale, SystemLocale,
    and UserLocale, and emits <UILanguage> ONLY when --ui-language is explicitly
    provided/matched so localized ISOs (e.g. ru-RU) never crash OOBE.
  - Dual AsiWin boot profile support:
      * gaming_wx    (GamingThinEL2, default, win_flags=0x0000000793cf13bf)
      * security_nv2 (SecurityDevNV2,         win_flags=0x00000007f3cf13bf)
  - BitLocker safe default: writes PreventDeviceEncryption=1 in specialize unless
    --allow-auto-bitlocker is explicitly passed (prevents Win11 24H2+ silent brick
    when no verified ASIWIN_EL2_VAULT is configured).
  - Dynamic --image-index (no hardcoded index 3 or mismatched Pro KMS product key)
    and AutoLogon LogonCount capped cleanly (default 1, never 99).
"""
from __future__ import annotations

import argparse
import base64
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any
from xml.sax.saxutils import escape

DEFAULT_OUT_ISO = Path("/Volumes/w11-dev/images/autounattend.iso")
DEFAULT_XML_COPY = Path(__file__).resolve().parent / "autounattend.xml"

MAX_UNATTEND_CMD_LEN = 250
MAX_LOGON_COUNT = 5

BOOT_PROFILES: dict[str, dict[str, Any]] = {
    "gaming_wx": {
        "boot_profile": "GamingThinEL2",
        "slug": "gaming_wx",
        "el2_wx": 1,
        "feat_nv2": 0,
        "win_flags": "0x0000000793cf13bf",
        "enforce_hypervisor_off": 1,
        "hypervisorlaunchtype": "off",
    },
    "security_nv2": {
        "boot_profile": "SecurityDevNV2",
        "slug": "security_nv2",
        "el2_wx": 1,
        "feat_nv2": 1,
        "win_flags": "0x00000007f3cf13bf",
        "enforce_hypervisor_off": 0,
        "hypervisorlaunchtype": "auto",
    },
}

BOOT_PROFILE_ALIASES: dict[str, str] = {
    "gaming_wx": "gaming_wx",
    "gamingthinel2": "gaming_wx",
    "security_nv2": "security_nv2",
    "securitydevnv2": "security_nv2",
}

DEFAULT_KEYBOARD_LAYOUTS: dict[str, str] = {
    "en-us": "0409:00000409",
    "en-gb": "0809:00000809",
    "ru-ru": "0419:00000419",
    "de-de": "0407:00000407",
    "fr-fr": "040c:0000040c",
    "es-es": "0c0a:0000040a",
    "it-it": "0410:00000410",
    "pt-br": "0416:00000416",
    "uk-ua": "0422:00000422",
    "kk-kz": "043f:0000043f",
    "pl-pl": "0415:00000415",
    "ja-jp": "0411:{03B5835F-F03C-411B-9CE2-AA23E1171E36}{A76C93D9-5523-4E90-AAFA-4DB112F9AC76}",
    "ko-kr": "0412:{A028AE76-01B1-46C2-99C4-ACD9858AE02F}{B5FE1F02-D5F2-4445-9C03-C568F23C99A1}",
    "zh-cn": "0804:{81D4E9C9-1D3B-41BC-9E6C-4B40BF79E35E}{FA550B04-5AD7-411F-A5AC-CA038EC515D7}",
}

DOS_RESERVED_DEVICES: frozenset[str] = frozenset(
    {
        "con",
        "prn",
        "aux",
        "nul",
        "conin$",
        "conout$",
        *(f"com{i}" for i in range(1, 10)),
        *(f"lpt{i}" for i in range(1, 10)),
    }
)

WINDOWS_RESERVED_USERNAMES: frozenset[str] = frozenset(
    {
        "administrator",
        "admin",
        "guest",
        "defaultaccount",
        "wdagutilityaccount",
        "system",
        "local service",
        "network service",
        "default",
        "public",
        "all users",
        "default user",
        "users",
        "administrators",
        "guests",
        "everyone",
        "none",
        "anonymous logon",
        "creator owner",
        *DOS_RESERVED_DEVICES,
    }
)

FORBIDDEN_USERNAME_CHARS: frozenset[str] = frozenset('"/\\[]:;|=,+*?<>@')

_RE_BCP47 = re.compile(r"^[A-Za-z]{2,3}(?:-[A-Za-z0-9]{2,8})*$")
_RE_NETBIOS = re.compile(r"^[A-Za-z0-9](?:[A-Za-z0-9-]{0,13}[A-Za-z0-9])?$")
_RE_KB_TOKEN = re.compile(
    r"^(?:[0-9A-Fa-f]{4}:(?:[0-9A-Fa-f]{8}|\{[0-9A-Fa-f-]{36}\}(?:\{[0-9A-Fa-f-]{36}\})?)|[A-Za-z]{2,3}(?:-[A-Za-z0-9]{2,8})*)$"
)
_RE_PRODUCT_KEY = re.compile(r"^[A-Za-z0-9]{5}(?:-[A-Za-z0-9]{5}){4}$")

LAB_GATES = (
    "BypassTPMCheck",
    "BypassSecureBootCheck",
    "BypassRAMCheck",
    "BypassCPUCheck",
    "BypassStorageCheck",
)

BEACON_PS1 = (
    "$ts = Get-Date -Format o\r\n"
    "Add-Content -Path C:\\asiwin-ok.txt -Value ('ASIWIN_DESKTOP_READY ' + $ts)\r\n"
    "$ports = @([System.IO.Ports.SerialPort]::GetPortNames())\r\n"
    "if ($ports.Count -eq 0) { $ports = @('COM1') }\r\n"
    "foreach ($n in $ports) {\r\n"
    "  try {\r\n"
    "    $p = New-Object System.IO.Ports.SerialPort $n,115200,None,8,one\r\n"
    "    $p.WriteTimeout = 1500\r\n"
    "    $p.Open()\r\n"
    "    $p.WriteLine('ASIWIN_DESKTOP_READY')\r\n"
    "    $p.Close()\r\n"
    "  } catch {}\r\n"
    "}\r\n"
)

BEACON_CMD = (
    "@echo off\r\n"
    "echo ASIWIN_DESKTOP_READY %DATE% %TIME% >> C:\\asiwin-ok.txt\r\n"
    "powershell.exe -NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File C:\\asiwin-beacon.ps1\r\n"
    "echo ASIWIN_DESKTOP_READY > \\\\.\\COM1 2>nul\r\n"
)


# ---------------------------------------------------------------------------
# Strict Validators & Encoders
# ---------------------------------------------------------------------------

def validate_computer_name(computer_name: str) -> str:
    """Validate Windows NetBIOS ComputerName (1..15 ASCII letters/digits/hyphen)."""
    if not isinstance(computer_name, str) or not computer_name:
        raise ValueError("computer_name must be a non-empty string")
    if computer_name != computer_name.strip():
        raise ValueError(f"computer_name must not have leading/trailing whitespace: {computer_name!r}")
    if not computer_name.isascii():
        raise ValueError(f"computer_name must be ASCII only: {computer_name!r}")
    if len(computer_name) > 15:
        raise ValueError(f"computer_name exceeds 15-char NetBIOS limit ({len(computer_name)}): {computer_name!r}")
    if not _RE_NETBIOS.match(computer_name):
        raise ValueError(
            f"computer_name contains invalid characters or leading/trailing hyphen: {computer_name!r}"
        )
    if computer_name.isdigit():
        raise ValueError(f"computer_name must not consist solely of digits: {computer_name!r}")
    if computer_name.lower() in DOS_RESERVED_DEVICES:
        raise ValueError(f"computer_name uses a reserved Windows device name: {computer_name!r}")
    return computer_name


def validate_username(username: str, computer_name: str | None = None) -> str:
    """Validate Windows local SAM account name against reserved names, ASCII, and NetBIOS collision."""
    if not isinstance(username, str) or not username:
        raise ValueError("username must be a non-empty string")
    if username != username.strip():
        raise ValueError(f"username must not have leading/trailing whitespace: {username!r}")
    if not username.isascii():
        raise ValueError(f"username must be ASCII only (non-ASCII rejected): {username!r}")
    if any(ord(ch) < 32 or ord(ch) == 127 for ch in username):
        raise ValueError(f"username must not contain control characters: {username!r}")
    if len(username) > 20:
        raise ValueError(f"username exceeds Windows SAM 20-char limit ({len(username)}): {username!r}")
    bad = sorted({ch for ch in username if ch in FORBIDDEN_USERNAME_CHARS})
    if bad:
        raise ValueError(f"username contains forbidden Windows SAM characters {bad}: {username!r}")
    if username.endswith(".") or all(ch in ". " for ch in username):
        raise ValueError(f"username cannot end with '.' or consist only of dots/spaces: {username!r}")

    low = username.lower()
    base_before_dot = low.split(".", 1)[0]
    if low in WINDOWS_RESERVED_USERNAMES or base_before_dot in DOS_RESERVED_DEVICES:
        raise ValueError(f"username uses a reserved Windows account or device name: {username!r}")

    if computer_name is not None and low == computer_name.lower():
        raise ValueError(
            f"username ({username!r}) must not match computer_name ({computer_name!r}) case-insensitively"
        )
    return username


def validate_display_name(display_name: str | None, fallback_username: str) -> str:
    """Validate optional user DisplayName (defaults to username when omitted)."""
    resolved = fallback_username if display_name is None else display_name
    if not isinstance(resolved, str) or not resolved.strip():
        raise ValueError("display_name must be a non-empty string")
    if len(resolved) > 64:
        raise ValueError(f"display_name exceeds 64 characters ({len(resolved)})")
    if any(ord(ch) < 32 or ord(ch) == 127 for ch in resolved):
        raise ValueError("display_name must not contain control characters")
    return resolved


def validate_password(password: str) -> str:
    """Validate password (empty allowed for passwordless local account; rejects control chars/NUL)."""
    if not isinstance(password, str):
        raise ValueError("password must be a string")
    if len(password) > 127:
        raise ValueError(f"password exceeds Windows Unattend 127-char limit ({len(password)})")
    if any(ch in ("\x00", "\r", "\n") for ch in password):
        raise ValueError("password must not contain NUL, CR, or LF characters")
    return password


def encode_unattend_password(password: str, *, suffix: str = "Password") -> tuple[str, bool]:
    """Encode a Windows Unattend password.

    Per Microsoft Unattend specification:
      - Non-empty password -> Base64(UTF-16LE(password + 'Password')), PlainText=false.
      - Empty password     -> empty Value '', PlainText=true.
    """
    validate_password(password)
    if not password:
        return "", True
    encoded = base64.b64encode((password + suffix).encode("utf-16-le")).decode("ascii")
    return encoded, False


def validate_locale(locale: str, *, field_name: str = "locale") -> str:
    if not isinstance(locale, str) or not _RE_BCP47.match(locale.strip()):
        raise ValueError(f"{field_name} must be a valid BCP-47 tag (e.g. 'en-US', 'ru-RU'): {locale!r}")
    return locale.strip()


def resolve_keyboard_layout(keyboard_layout: str | None, locale: str) -> str:
    """Resolve and validate Windows InputLocale (single or semicolon-delimited layouts)."""
    if keyboard_layout is None or not keyboard_layout.strip():
        return DEFAULT_KEYBOARD_LAYOUTS.get(locale.lower(), locale)
    parts = [p.strip() for p in keyboard_layout.split(";") if p.strip()]
    if not parts:
        raise ValueError(f"keyboard_layout must not be empty: {keyboard_layout!r}")
    for tok in parts:
        if not _RE_KB_TOKEN.match(tok):
            raise ValueError(f"Invalid keyboard_layout token {tok!r} in {keyboard_layout!r}")
    return ";".join(parts)


def normalize_boot_profile(boot_profile: str) -> str:
    key = (boot_profile or "").strip().lower()
    if key not in BOOT_PROFILE_ALIASES:
        raise ValueError(
            f"Unsupported boot_profile {boot_profile!r}; expected one of: gaming_wx, security_nv2"
        )
    return BOOT_PROFILE_ALIASES[key]


def validate_image_index(image_index: int | None) -> int | None:
    if image_index is None:
        return None
    if isinstance(image_index, bool) or not isinstance(image_index, int) or image_index < 1:
        raise ValueError(f"image_index must be None or an integer >= 1, got {image_index!r}")
    return image_index


def validate_logon_count(logon_count: int) -> int:
    if isinstance(logon_count, bool) or not isinstance(logon_count, int):
        raise ValueError(f"logon_count must be an integer, got {logon_count!r}")
    if not (1 <= logon_count <= MAX_LOGON_COUNT):
        raise ValueError(
            f"logon_count must be between 1 and {MAX_LOGON_COUNT} (got {logon_count}); never use 99"
        )
    return logon_count


def select_image_index_from_wim_xml(wim_xml: str, preferred_edition: str = "Windows 11 Pro") -> int:
    """Dynamically resolve a WIM /IMAGE/INDEX from WIM XML metadata (fallback: first available index)."""
    root = ET.fromstring(wim_xml)
    indices: list[tuple[int, str]] = []
    for img in root.findall(".//IMAGE"):
        raw_idx = img.attrib.get("INDEX")
        if not raw_idx or not raw_idx.isdigit():
            continue
        idx = int(raw_idx)
        name_el = img.find("NAME")
        disp_el = img.find("DISPLAYNAME")
        label = (name_el.text if name_el is not None and name_el.text else "") or (
            disp_el.text if disp_el is not None and disp_el.text else ""
        )
        indices.append((idx, label.strip()))

    if not indices:
        raise ValueError("No <IMAGE INDEX=...> entries found in WIM metadata XML")

    pref_low = preferred_edition.strip().lower()
    for idx, label in indices:
        if label.lower() == pref_low:
            return idx
    for idx, label in indices:
        if pref_low and pref_low in label.lower():
            return idx
    return indices[0][0]


# ---------------------------------------------------------------------------
# XML Renderer
# ---------------------------------------------------------------------------

def render_autounattend_xml(
    *,
    image_index: int | None = 1,
    edition_name: str | None = None,
    product_key: str | None = None,
    locale: str = "en-US",
    keyboard_layout: str | None = None,
    input_locale: str | None = None,
    ui_language: str | None = None,
    username: str = "asiwin",
    display_name: str | None = None,
    password: str = "asiwin",
    computer_name: str = "ASIWIN-VM",
    boot_profile: str = "gaming_wx",
    whql_signed: bool = False,
    allow_auto_bitlocker: bool = False,
    logon_count: int = 1,
    shutdown_delay: int = 25,
    shutdown_after_install: bool = True,
) -> str:
    # 1. Strict upfront validation
    computer_name = validate_computer_name(computer_name)
    username = validate_username(username, computer_name=computer_name)
    resolved_display_name = validate_display_name(display_name, fallback_username=username)
    pw_value, pw_plaintext = encode_unattend_password(password)
    pw_plaintext_str = "true" if pw_plaintext else "false"

    locale = validate_locale(locale, field_name="locale")
    resolved_kb = resolve_keyboard_layout(
        keyboard_layout if keyboard_layout is not None else input_locale,
        locale,
    )
    resolved_ui_lang = (
        validate_locale(ui_language, field_name="ui_language")
        if ui_language is not None and ui_language.strip()
        else None
    )

    profile_slug = normalize_boot_profile(boot_profile)
    profile_cfg = BOOT_PROFILES[profile_slug]
    image_index = validate_image_index(image_index)
    logon_count = validate_logon_count(logon_count)

    if product_key is not None and product_key.strip():
        pk_clean = product_key.strip().upper()
        if not _RE_PRODUCT_KEY.match(pk_clean):
            raise ValueError(f"Invalid Windows product key format: {product_key!r}")
        resolved_product_key = pk_clean
    else:
        resolved_product_key = ""

    # 2. WinPE LabConfig bypasses
    lab_cmds = []
    for order, gate in enumerate(LAB_GATES, start=1):
        lab_cmds.append(
            f'        <RunSynchronousCommand wcm:action="add">\n'
            f"          <Order>{order}</Order>\n"
            f"          <Description>LabConfig {gate}</Description>\n"
            f"          <Path>reg.exe add HKLM\\SYSTEM\\Setup\\LabConfig /v {gate} /t REG_DWORD /d 1 /f</Path>\n"
            f"        </RunSynchronousCommand>"
        )

    # 3. Dynamic ImageInstall / InstallFrom block (never hardcoded to index 3)
    install_from_block = ""
    if edition_name is not None and edition_name.strip():
        install_from_block = (
            "          <InstallFrom>\n"
            '            <MetaData wcm:action="add">\n'
            "              <Key>/IMAGE/NAME</Key>\n"
            f"              <Value>{escape(edition_name.strip())}</Value>\n"
            "            </MetaData>\n"
            "          </InstallFrom>\n"
        )
    elif image_index is not None:
        install_from_block = (
            "          <InstallFrom>\n"
            '            <MetaData wcm:action="add">\n'
            "              <Key>/IMAGE/INDEX</Key>\n"
            f"              <Value>{image_index}</Value>\n"
            "            </MetaData>\n"
            "          </InstallFrom>\n"
        )

    # Empty <Key></Key> skips retail key prompt cleanly across ANY dynamic --image-index
    product_key_block = (
        "        <ProductKey>\n"
        f"          <Key>{escape(resolved_product_key)}</Key>\n"
        "          <WillShowUI>OnError</WillShowUI>\n"
        "        </ProductKey>\n"
    )

    # 4. WinPE & OOBE International-Core blocks (omit UILanguage unless explicitly supplied!)
    winpe_ui_setup_block = ""
    winpe_ui_lang_line = ""
    oobe_ui_lang_line = ""
    if resolved_ui_lang is not None:
        winpe_ui_setup_block = (
            "      <SetupUILanguage>\n"
            f"        <UILanguage>{escape(resolved_ui_lang)}</UILanguage>\n"
            "      </SetupUILanguage>\n"
        )
        winpe_ui_lang_line = f"      <UILanguage>{escape(resolved_ui_lang)}</UILanguage>\n"
        oobe_ui_lang_line = f"      <UILanguage>{escape(resolved_ui_lang)}</UILanguage>\n"

    # 5. Specialize RunSynchronous commands (BypassNRO, BitLocker safe default, BootProfile metadata)
    specialize_specs: list[tuple[str, str]] = [
        (
            "Allow local account OOBE without network",
            "reg.exe add HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\OOBE /v BypassNRO /t REG_DWORD /d 1 /f",
        ),
    ]
    if not allow_auto_bitlocker:
        specialize_specs.append(
            (
                "Prevent Win11 24H2+ silent BitLocker without verified ASIWIN_EL2_VAULT",
                "reg.exe add HKLM\\SYSTEM\\CurrentControlSet\\Control\\BitLocker /v PreventDeviceEncryption /t REG_DWORD /d 1 /f",
            )
        )
    specialize_specs.extend(
        [
            (
                "Enable Windows Feature Update MoSetup compatibility",
                "reg.exe add HKLM\\SYSTEM\\Setup\\MoSetup /v AllowUpgradesWithUnsupportedTPMOrCPU /t REG_DWORD /d 1 /f",
            ),
            (
                "Persist AsiWin BootGuard profile",
                f"reg.exe add HKLM\\SOFTWARE\\AsiWin\\BootGuard /v BootProfile /t REG_SZ /d {profile_cfg['boot_profile']} /f",
            ),
            (
                "Persist AsiWin BootGuard EnforceHypervisorOff",
                f"reg.exe add HKLM\\SOFTWARE\\AsiWin\\BootGuard /v EnforceHypervisorOff /t REG_DWORD /d {profile_cfg['enforce_hypervisor_off']} /f",
            ),
            (
                "Persist AsiWin BootGuard WinFlags",
                f"reg.exe add HKLM\\SOFTWARE\\AsiWin\\BootGuard /v WinFlags /t REG_SZ /d {profile_cfg['win_flags']} /f",
            ),
        ]
    )
    if profile_slug == "gaming_wx":
        specialize_specs.extend(
            [
                (
                    "Disable VBS for GamingThinEL2",
                    "reg.exe add HKLM\\SYSTEM\\CurrentControlSet\\Control\\DeviceGuard /v EnableVirtualizationBasedSecurity /t REG_DWORD /d 0 /f",
                ),
                (
                    "Disable HVCI for GamingThinEL2",
                    "reg.exe add HKLM\\SYSTEM\\CurrentControlSet\\Control\\DeviceGuard\\Scenarios\\HypervisorEnforcedCodeIntegrity /v Enabled /t REG_DWORD /d 0 /f",
                ),
            ]
        )
    elif not whql_signed:
        specialize_specs.append(
            (
                "Keep HVCI off for Tier-B test-signed AppleAns.sys",
                "reg.exe add HKLM\\SYSTEM\\CurrentControlSet\\Control\\DeviceGuard\\Scenarios\\HypervisorEnforcedCodeIntegrity /v Enabled /t REG_DWORD /d 0 /f",
            )
        )

    specialize_xml = []
    for order, (desc, cmd_path) in enumerate(specialize_specs, start=1):
        if len(cmd_path) > MAX_UNATTEND_CMD_LEN:
            raise ValueError(
                f"specialize RunSynchronousCommand #{order} exceeds {MAX_UNATTEND_CMD_LEN} chars ({len(cmd_path)}): {cmd_path}"
            )
        specialize_xml.append(
            f'        <RunSynchronousCommand wcm:action="add">\n'
            f"          <Order>{order}</Order>\n"
            f"          <Description>{escape(desc)}</Description>\n"
            f"          <Path>{escape(cmd_path)}</Path>\n"
            f"        </RunSynchronousCommand>"
        )

    # 6. FirstLogonCommands (strictly within 250-char SynchronousCommand limit)
    vsm_launch = "auto" if (profile_slug == "security_nv2" and whql_signed) else "off"
    first_logon_specs: list[tuple[str, str]] = [
        (
            f"Configure hypervisorlaunchtype ({profile_cfg['boot_profile']})",
            f"cmd /c bcdedit /set hypervisorlaunchtype {profile_cfg['hypervisorlaunchtype']}",
        ),
        (
            f"Configure vsmlaunchtype ({profile_cfg['boot_profile']})",
            f"cmd /c bcdedit /set vsmlaunchtype {vsm_launch}",
        ),
    ]
    if whql_signed:
        first_logon_specs.append(("Disable test signing (WHQL)", "cmd /c bcdedit /set testsigning off"))
        first_logon_specs.append(("Enable driver integrity checks (WHQL)", "cmd /c bcdedit /set nointegritychecks off"))
    else:
        first_logon_specs.append(("Enable test signing (Tier-B)", "cmd /c bcdedit /set testsigning on"))
        first_logon_specs.append(("Allow test-signed boot drivers", "cmd /c bcdedit /set nointegritychecks on"))

    first_logon_specs.extend(
        [
            ("Enable kernel debug", "cmd /c bcdedit /debug on"),
            ("Configure COM1 115200 KD", "cmd /c bcdedit /dbgsettings serial debugport:1 baudrate:115200"),
            ("Disable display timeout", "cmd /c powercfg /change monitor-timeout-ac 0"),
            ("Disable standby timeout", "cmd /c powercfg /change standby-timeout-ac 0"),
            ("Write install marker", "cmd /c echo ASIWIN_DESKTOP_READY %DATE% %TIME% > C:\\asiwin-ok.txt"),
            ("Record bcdedit state", "cmd /c bcdedit /enum >> C:\\asiwin-ok.txt"),
            (
                "Copy beacon scripts from UNATTEND media",
                "cmd /c for %d in (D E F G) do if exist %d:\\asiwin-beacon.cmd copy /y %d:\\asiwin-beacon.* C:\\",
            ),
            (
                "Register persistent desktop beacon",
                "cmd /c reg add HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run /v AsiWinBeacon /t REG_SZ /d C:\\asiwin-beacon.cmd /f",
            ),
            ("Run desktop serial beacon", "cmd /c if exist C:\\asiwin-beacon.cmd call C:\\asiwin-beacon.cmd"),
            ("Direct COM1 beacon", "cmd /c echo ASIWIN_DESKTOP_READY > \\\\.\\COM1"),
        ]
    )
    if shutdown_after_install:
        ping_count = max(5, shutdown_delay) + 1
        first_logon_specs.append(
            (
                "Soak desktop then clean ACPI poweroff",
                f"cmd /c ping -n {ping_count} 127.0.0.1 >nul & shutdown /s /t 5",
            )
        )

    first_logon_xml = []
    for order, (desc, cmdline) in enumerate(first_logon_specs, start=1):
        if len(cmdline) > MAX_UNATTEND_CMD_LEN:
            raise ValueError(
                f"FirstLogonCommand #{order} exceeds {MAX_UNATTEND_CMD_LEN} chars ({len(cmdline)}): {cmdline}"
            )
        first_logon_xml.append(
            f'        <SynchronousCommand wcm:action="add">\n'
            f"          <Order>{order}</Order>\n"
            f"          <Description>{escape(desc)}</Description>\n"
            f"          <CommandLine>{escape(cmdline)}</CommandLine>\n"
            f"        </SynchronousCommand>"
        )

    xml_text = f"""<?xml version="1.0" encoding="utf-8"?>
<unattend xmlns="urn:schemas-microsoft-com:unattend">

  <settings pass="windowsPE">
    <component name="Microsoft-Windows-International-Core-WinPE"
               processorArchitecture="arm64"
               publicKeyToken="31bf3856ad364e35"
               language="neutral"
               versionScope="nonSxS"
               xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
{winpe_ui_setup_block}      <InputLocale>{escape(resolved_kb)}</InputLocale>
      <SystemLocale>{escape(locale)}</SystemLocale>
{winpe_ui_lang_line}      <UserLocale>{escape(locale)}</UserLocale>
    </component>

    <component name="Microsoft-Windows-Setup"
               processorArchitecture="arm64"
               publicKeyToken="31bf3856ad364e35"
               language="neutral"
               versionScope="nonSxS"
               xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
      <RunSynchronous>
{chr(10).join(lab_cmds)}
      </RunSynchronous>

      <DiskConfiguration>
        <WillShowUI>OnError</WillShowUI>
        <Disk wcm:action="add">
          <DiskID>0</DiskID>
          <WillWipeDisk>true</WillWipeDisk>
          <CreatePartitions>
            <CreatePartition wcm:action="add">
              <Order>1</Order>
              <Type>EFI</Type>
              <Size>260</Size>
            </CreatePartition>
            <CreatePartition wcm:action="add">
              <Order>2</Order>
              <Type>MSR</Type>
              <Size>16</Size>
            </CreatePartition>
            <CreatePartition wcm:action="add">
              <Order>3</Order>
              <Type>Primary</Type>
              <Extend>true</Extend>
            </CreatePartition>
          </CreatePartitions>
          <ModifyPartitions>
            <ModifyPartition wcm:action="add">
              <Order>1</Order>
              <PartitionID>1</PartitionID>
              <Format>FAT32</Format>
              <Label>EFI</Label>
            </ModifyPartition>
            <ModifyPartition wcm:action="add">
              <Order>2</Order>
              <PartitionID>2</PartitionID>
            </ModifyPartition>
            <ModifyPartition wcm:action="add">
              <Order>3</Order>
              <PartitionID>3</PartitionID>
              <Format>NTFS</Format>
              <Label>Windows</Label>
              <Letter>C</Letter>
            </ModifyPartition>
          </ModifyPartitions>
        </Disk>
      </DiskConfiguration>

      <ImageInstall>
        <OSImage>
{install_from_block}          <InstallTo>
            <DiskID>0</DiskID>
            <PartitionID>3</PartitionID>
          </InstallTo>
          <WillShowUI>OnError</WillShowUI>
        </OSImage>
      </ImageInstall>

      <UserData>
        <AcceptEula>true</AcceptEula>
{product_key_block}      </UserData>
    </component>
  </settings>

  <settings pass="specialize">
    <component name="Microsoft-Windows-Shell-Setup"
               processorArchitecture="arm64"
               publicKeyToken="31bf3856ad364e35"
               language="neutral"
               versionScope="nonSxS"
               xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
      <ComputerName>{escape(computer_name)}</ComputerName>
    </component>

    <component name="Microsoft-Windows-Deployment"
               processorArchitecture="arm64"
               publicKeyToken="31bf3856ad364e35"
               language="neutral"
               versionScope="nonSxS"
               xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
      <RunSynchronous>
{chr(10).join(specialize_xml)}
      </RunSynchronous>
    </component>
  </settings>

  <settings pass="oobeSystem">
    <component name="Microsoft-Windows-International-Core"
               processorArchitecture="arm64"
               publicKeyToken="31bf3856ad364e35"
               language="neutral"
               versionScope="nonSxS"
               xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
      <InputLocale>{escape(resolved_kb)}</InputLocale>
      <SystemLocale>{escape(locale)}</SystemLocale>
{oobe_ui_lang_line}      <UserLocale>{escape(locale)}</UserLocale>
    </component>

    <component name="Microsoft-Windows-Shell-Setup"
               processorArchitecture="arm64"
               publicKeyToken="31bf3856ad364e35"
               language="neutral"
               versionScope="nonSxS"
               xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
      <OOBE>
        <HideEULAPage>true</HideEULAPage>
        <HideLocalAccountScreen>true</HideLocalAccountScreen>
        <HideOEMRegistrationScreen>true</HideOEMRegistrationScreen>
        <HideOnlineAccountScreens>true</HideOnlineAccountScreens>
        <HideWirelessSetupInOOBE>true</HideWirelessSetupInOOBE>
        <ProtectYourPC>3</ProtectYourPC>
      </OOBE>

      <UserAccounts>
        <LocalAccounts>
          <LocalAccount wcm:action="add">
            <Name>{escape(username)}</Name>
            <Group>Administrators</Group>
            <DisplayName>{escape(resolved_display_name)}</DisplayName>
            <Password>
              <Value>{escape(pw_value)}</Value>
              <PlainText>{pw_plaintext_str}</PlainText>
            </Password>
          </LocalAccount>
        </LocalAccounts>
      </UserAccounts>

      <AutoLogon>
        <Enabled>true</Enabled>
        <LogonCount>{logon_count}</LogonCount>
        <Username>{escape(username)}</Username>
        <Password>
          <Value>{escape(pw_value)}</Value>
          <PlainText>{pw_plaintext_str}</PlainText>
        </Password>
      </AutoLogon>

      <FirstLogonCommands>
{chr(10).join(first_logon_xml)}
      </FirstLogonCommands>
    </component>
  </settings>

</unattend>
"""
    # Strict XML parse verification before returning
    ET.fromstring(xml_text)
    return xml_text


def build_iso(xml_text: str, out_iso: Path, xml_copy: Path | None = None) -> Path:
    out_iso.parent.mkdir(parents=True, exist_ok=True)
    if xml_copy is not None:
        xml_copy.parent.mkdir(parents=True, exist_ok=True)
        xml_copy.write_text(xml_text, encoding="utf-8")

    with tempfile.TemporaryDirectory(prefix="asiwin_unattend_") as tmp:
        stage = Path(tmp) / "iso_root"
        stage.mkdir()
        (stage / "autounattend.xml").write_text(xml_text, encoding="utf-8")
        (stage / "asiwin-beacon.ps1").write_text(BEACON_PS1, encoding="ascii")
        (stage / "asiwin-beacon.cmd").write_text(BEACON_CMD, encoding="ascii")

        if out_iso.exists():
            out_iso.unlink()

        cmd = [
            "/usr/bin/hdiutil",
            "makehybrid",
            "-iso",
            "-joliet",
            "-default-volume-name",
            "UNATTEND",
            "-o",
            str(out_iso),
            str(stage),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True, check=False)
        if res.returncode != 0 or not out_iso.exists():
            raise RuntimeError(
                f"hdiutil makehybrid failed ({res.returncode}): {res.stderr or res.stdout}"
            )
    return out_iso


def _parse_image_index_arg(raw: str) -> int | None:
    if raw.strip().lower() in ("auto", "none"):
        return None
    try:
        val = int(raw)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(
            f"--image-index must be a positive integer or 'auto', got {raw!r}"
        ) from exc
    if val < 1:
        raise argparse.ArgumentTypeError(f"--image-index must be >= 1, got {val}")
    return val


def build_arg_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="Generate validated ARM64 autounattend.xml and build autounattend.iso"
    )
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT_ISO, help="Output ISO path")
    ap.add_argument("--xml-copy", type=Path, default=DEFAULT_XML_COPY, help="Save a readable copy of autounattend.xml")
    ap.add_argument(
        "--xml-only",
        action="store_true",
        help="Write --xml-copy only without invoking hdiutil to build an ISO",
    )
    ap.add_argument(
        "--image-index",
        "--index",
        dest="image_index",
        type=_parse_image_index_arg,
        default=1,
        help="Dynamic WIM image index (>=1, or 'auto' to omit /IMAGE/INDEX; default 1)",
    )
    ap.add_argument("--edition-name", default=None, help="Optional WIM /IMAGE/NAME instead of numeric index")
    ap.add_argument("--product-key", default=None, help="Optional 25-char Windows product key (default empty skip)")
    ap.add_argument("--locale", default="en-US", help="System/User BCP-47 locale (default en-US)")
    ap.add_argument(
        "--keyboard-layout",
        default=None,
        help="Windows InputLocale layout(s), e.g. 0409:00000409 or 0409:00000409;0419:00000419 (default derived from --locale)",
    )
    ap.add_argument(
        "--ui-language",
        default=None,
        help="Optional explicit UILanguage (omit to preserve ISO native language and avoid ru-RU OOBE crash)",
    )
    ap.add_argument("--username", default="asiwin", help="Local admin ASCII username (default asiwin)")
    ap.add_argument("--display-name", default=None, help="Local admin display name (default matches --username)")
    ap.add_argument("--password", default="asiwin", help="Local admin password (UTF-16LE Base64 encoded when non-empty)")
    ap.add_argument("--computer-name", default="ASIWIN-VM", help="NetBIOS computer name (1..15 ASCII chars; default ASIWIN-VM)")
    ap.add_argument(
        "--boot-profile",
        choices=("gaming_wx", "security_nv2"),
        default="gaming_wx",
        help="AsiWin EL2 boot profile (gaming_wx=GamingThinEL2 [default], security_nv2=SecurityDevNV2)",
    )
    ap.add_argument(
        "--whql-signed",
        action="store_true",
        help="Drivers carry Microsoft WHQL/Attestation signatures (enables vsmlaunchtype=auto in security_nv2, testsigning=off)",
    )
    ap.add_argument(
        "--allow-auto-bitlocker",
        action="store_true",
        help="Allow Windows 11 automatic BitLocker Device Encryption (default OFF -> writes PreventDeviceEncryption=1)",
    )
    ap.add_argument(
        "--logon-count",
        type=int,
        default=1,
        help=f"AutoLogon LogonCount (1..{MAX_LOGON_COUNT}; default 1)",
    )
    ap.add_argument("--shutdown-delay", type=int, default=25, help="Desktop soak seconds before clean shutdown")
    ap.add_argument("--no-shutdown", action="store_true", help="Do not power off automatically after FirstLogon")
    return ap


def main(argv: list[str] | None = None) -> int:
    ap = build_arg_parser()
    args = ap.parse_args(argv)

    xml_text = render_autounattend_xml(
        image_index=args.image_index,
        edition_name=args.edition_name,
        product_key=args.product_key,
        locale=args.locale,
        keyboard_layout=args.keyboard_layout,
        ui_language=args.ui_language,
        username=args.username,
        display_name=args.display_name,
        password=args.password,
        computer_name=args.computer_name,
        boot_profile=args.boot_profile,
        whql_signed=args.whql_signed,
        allow_auto_bitlocker=args.allow_auto_bitlocker,
        logon_count=args.logon_count,
        shutdown_delay=args.shutdown_delay,
        shutdown_after_install=not args.no_shutdown,
    )

    if args.xml_only:
        args.xml_copy.parent.mkdir(parents=True, exist_ok=True)
        args.xml_copy.write_text(xml_text, encoding="utf-8")
        print(
            f"Saved XML copy: {args.xml_copy} "
            f"[image_index={args.image_index}, user={args.username}, profile={args.boot_profile}]"
        )
        return 0

    iso_path = build_iso(xml_text, args.out, xml_copy=args.xml_copy)
    size = iso_path.stat().st_size
    print(
        f"Created {iso_path} ({size} bytes) "
        f"[image_index={args.image_index}, user={args.username}, profile={args.boot_profile}]"
    )
    print(f"Saved XML copy: {args.xml_copy}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
