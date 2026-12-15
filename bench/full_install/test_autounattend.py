#!/usr/bin/env python3
"""
Unit & contract tests for bench/full_install/make_autounattend_iso.py,
bench/full_install/autounattend.xml, and AsiWin Windows runtime PowerShell scripts.
"""
from __future__ import annotations

import base64
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

import pytest

FULL_INSTALL_DIR = Path(__file__).resolve().parent
REPO_ROOT = FULL_INSTALL_DIR.parent.parent
if str(FULL_INSTALL_DIR) not in sys.path:
    sys.path.insert(0, str(FULL_INSTALL_DIR))

import make_autounattend_iso as mau  # noqa: E402

NS = {"u": "urn:schemas-microsoft-com:unattend"}


def _parse_xml(xml_text: str) -> ET.Element:
    return ET.fromstring(xml_text)


def _find_text(root: ET.Element, xpath: str) -> str | None:
    el = root.find(xpath, NS)
    return el.text if el is not None else None


def _all_run_sync_paths(root: ET.Element, pass_name: str) -> list[str]:
    return [
        (el.text or "")
        for el in root.findall(
            f'.//u:settings[@pass="{pass_name}"]//u:RunSynchronousCommand/u:Path',
            NS,
        )
    ]


def _all_first_logon_cmds(root: ET.Element) -> list[str]:
    return [
        (el.text or "")
        for el in root.findall(
            './/u:settings[@pass="oobeSystem"]//u:FirstLogonCommands/u:SynchronousCommand/u:CommandLine',
            NS,
        )
    ]


# ---------------------------------------------------------------------------
# 1. Deprecated OOBE Tags & Checked-In autounattend.xml Contracts
# ---------------------------------------------------------------------------

def test_no_deprecated_skip_oobe_tags_in_generated_and_checked_in_xml() -> None:
    generated = mau.render_autounattend_xml()
    checked_in = (FULL_INSTALL_DIR / "autounattend.xml").read_text(encoding="utf-8")

    for label, xml_text in [("generated", generated), ("checked_in", checked_in)]:
        assert "SkipMachineOOBE" not in xml_text, f"{label} must not emit deprecated SkipMachineOOBE"
        assert "SkipUserOOBE" not in xml_text, f"{label} must not emit deprecated SkipUserOOBE"
        root = _parse_xml(xml_text)
        assert _find_text(root, './/u:OOBE/u:HideEULAPage') == "true"
        assert _find_text(root, './/u:OOBE/u:HideLocalAccountScreen') == "true"
        assert _find_text(root, './/u:OOBE/u:HideOEMRegistrationScreen') == "true"
        assert _find_text(root, './/u:OOBE/u:HideOnlineAccountScreens') == "true"
        assert _find_text(root, './/u:OOBE/u:HideWirelessSetupInOOBE') == "true"
        assert _find_text(root, './/u:OOBE/u:ProtectYourPC') == "3"
        assert _find_text(root, './/u:AutoLogon/u:LogonCount') == "1"

    assert checked_in == generated, "bench/full_install/autounattend.xml drifted from render_autounattend_xml()"


# ---------------------------------------------------------------------------
# 2. Strict Account & NetBIOS Validation
# ---------------------------------------------------------------------------

@pytest.mark.parametrize(
    "reserved_name",
    [
        "Administrator",
        "administrator",
        "Admin",
        "ADMIN",
        "Guest",
        "DefaultAccount",
        "WDAGUtilityAccount",
        "SYSTEM",
        "system",
        "CON",
        "con",
        "PRN",
        "AUX",
        "NUL",
        "COM1",
        "COM5",
        "COM9",
        "LPT1",
        "LPT9",
        "CON.txt",
        "Default",
        "Public",
        "All Users",
        "Default User",
    ],
)
def test_rejects_windows_reserved_usernames(reserved_name: str) -> None:
    with pytest.raises(ValueError, match="reserved"):
        mau.render_autounattend_xml(username=reserved_name)


@pytest.mark.parametrize(
    "non_ascii_user",
    [
        "Никита",
        "админ",
        "josé",
        "müller",
        "user🔥",
        "用户",
    ],
)
def test_rejects_non_ascii_usernames(non_ascii_user: str) -> None:
    with pytest.raises(ValueError, match="ASCII"):
        mau.render_autounattend_xml(username=non_ascii_user)


@pytest.mark.parametrize(
    "bad_user",
    [
        "",
        " leading",
        "trailing ",
        "a" * 21,
        "bob.",
        "...",
        "bad/name",
        "bad\\name",
        "bad:name",
        "bad@name",
        "bad*name",
        "bad<name>",
    ],
)
def test_rejects_malformed_usernames(bad_user: str) -> None:
    with pytest.raises(ValueError):
        mau.render_autounattend_xml(username=bad_user)


def test_rejects_username_matching_computer_name_case_insensitive() -> None:
    with pytest.raises(ValueError, match="must not match computer_name"):
        mau.render_autounattend_xml(username="nikita", computer_name="NIKITA")
    with pytest.raises(ValueError, match="must not match computer_name"):
        mau.render_autounattend_xml(username="MacWin", computer_name="macwin")


@pytest.mark.parametrize(
    "bad_pc",
    [
        "",
        "TOO-LONG-NETBIOS",  # 16 chars > 15
        "-leading",
        "trailing-",
        "bad_underscore",
        "bad space",
        "123456",
        "КОМП",
        "COM1",
        "NUL",
    ],
)
def test_rejects_invalid_computer_names(bad_pc: str) -> None:
    with pytest.raises(ValueError):
        mau.render_autounattend_xml(computer_name=bad_pc)


def test_accepts_valid_custom_account_and_unicode_display_name() -> None:
    xml_text = mau.render_autounattend_xml(
        username="nikita",
        display_name="Nikita <Dev> & Test",
        computer_name="ASIWIN-M4",
    )
    root = _parse_xml(xml_text)
    assert _find_text(root, './/u:LocalAccount/u:Name') == "nikita"
    assert _find_text(root, './/u:LocalAccount/u:DisplayName') == "Nikita <Dev> & Test"
    assert _find_text(root, './/u:settings[@pass="specialize"]//u:ComputerName') == "ASIWIN-M4"


# ---------------------------------------------------------------------------
# 3. Password UTF-16LE Base64 Encoding (Microsoft 'Password' Suffix)
# ---------------------------------------------------------------------------

def test_non_empty_password_encoded_utf16le_base64_with_password_suffix() -> None:
    secret = "S3cr3t!P@ss&<>"
    xml_text = mau.render_autounattend_xml(password=secret)
    root = _parse_xml(xml_text)

    expected_b64 = base64.b64encode((secret + "Password").encode("utf-16-le")).decode("ascii")

    for prefix in (".//u:LocalAccount/u:Password", ".//u:AutoLogon/u:Password"):
        assert _find_text(root, f"{prefix}/u:PlainText") == "false"
        val = _find_text(root, f"{prefix}/u:Value")
        assert val == expected_b64
        decoded = base64.b64decode(val.encode("ascii")).decode("utf-16-le")
        assert decoded == secret + "Password"

    assert secret not in xml_text


def test_empty_password_uses_plaintext_true_empty_value() -> None:
    xml_text = mau.render_autounattend_xml(password="")
    root = _parse_xml(xml_text)
    for prefix in (".//u:LocalAccount/u:Password", ".//u:AutoLogon/u:Password"):
        assert _find_text(root, f"{prefix}/u:PlainText") == "true"
        val = _find_text(root, f"{prefix}/u:Value")
        assert val in (None, "")


# ---------------------------------------------------------------------------
# 4. International-Core & Localized (ru-RU) OOBE Safety
# ---------------------------------------------------------------------------

def test_international_core_omits_ui_language_by_default_for_ru_ru_iso_safety() -> None:
    xml_text = mau.render_autounattend_xml(locale="ru-RU")
    root = _parse_xml(xml_text)

    oobe_intl = root.find(
        './/u:settings[@pass="oobeSystem"]/u:component[@name="Microsoft-Windows-International-Core"]',
        NS,
    )
    assert oobe_intl is not None
    assert _find_text(oobe_intl, "u:InputLocale") == "0419:00000419"
    assert _find_text(oobe_intl, "u:SystemLocale") == "ru-RU"
    assert _find_text(oobe_intl, "u:UserLocale") == "ru-RU"
    assert oobe_intl.find("u:UILanguage", NS) is None

    winpe_intl = root.find(
        './/u:settings[@pass="windowsPE"]/u:component[@name="Microsoft-Windows-International-Core-WinPE"]',
        NS,
    )
    assert winpe_intl is not None
    assert winpe_intl.find("u:UILanguage", NS) is None
    assert winpe_intl.find("u:SetupUILanguage", NS) is None


def test_international_core_emits_ui_language_only_when_explicitly_passed() -> None:
    xml_text = mau.render_autounattend_xml(
        locale="ru-RU",
        keyboard_layout="0409:00000409;0419:00000419",
        ui_language="ru-RU",
    )
    root = _parse_xml(xml_text)

    oobe_intl = root.find(
        './/u:settings[@pass="oobeSystem"]/u:component[@name="Microsoft-Windows-International-Core"]',
        NS,
    )
    assert oobe_intl is not None
    assert _find_text(oobe_intl, "u:InputLocale") == "0409:00000409;0419:00000419"
    assert _find_text(oobe_intl, "u:UILanguage") == "ru-RU"

    winpe_intl = root.find(
        './/u:settings[@pass="windowsPE"]/u:component[@name="Microsoft-Windows-International-Core-WinPE"]',
        NS,
    )
    assert winpe_intl is not None
    assert _find_text(winpe_intl, "u:SetupUILanguage/u:UILanguage") == "ru-RU"
    assert _find_text(winpe_intl, "u:UILanguage") == "ru-RU"


# ---------------------------------------------------------------------------
# 5. Boot Profiles, BitLocker Safe Default, Dynamic Image Index & LogonCount
# ---------------------------------------------------------------------------

def test_bitlocker_prevent_device_encryption_default_on_and_opt_out() -> None:
    default_root = _parse_xml(mau.render_autounattend_xml())
    spec_paths = _all_run_sync_paths(default_root, "specialize")
    assert any(
        "Control\\BitLocker" in p and "PreventDeviceEncryption" in p and "/d 1" in p
        for p in spec_paths
    )

    opt_in_root = _parse_xml(mau.render_autounattend_xml(allow_auto_bitlocker=True))
    opt_in_paths = _all_run_sync_paths(opt_in_root, "specialize")
    assert not any("PreventDeviceEncryption" in p for p in opt_in_paths)


def test_boot_profile_gaming_wx_vs_security_nv2_contracts() -> None:
    # Profile A: gaming_wx (default)
    g_root = _parse_xml(mau.render_autounattend_xml(boot_profile="gaming_wx"))
    g_spec = "\n".join(_all_run_sync_paths(g_root, "specialize"))
    g_fl = "\n".join(_all_first_logon_cmds(g_root))
    assert "BootProfile /t REG_SZ /d GamingThinEL2" in g_spec
    assert "EnforceHypervisorOff /t REG_DWORD /d 1" in g_spec
    assert "WinFlags /t REG_SZ /d 0x0000000793cf13bf" in g_spec
    assert "EnableVirtualizationBasedSecurity /t REG_DWORD /d 0" in g_spec
    assert "HypervisorEnforcedCodeIntegrity /v Enabled /t REG_DWORD /d 0" in g_spec
    assert "bcdedit /set hypervisorlaunchtype off" in g_fl
    assert "bcdedit /set vsmlaunchtype off" in g_fl
    assert "bcdedit /set testsigning on" in g_fl

    # Profile B: security_nv2 without WHQL (must keep vsmlaunchtype off to avoid 0x7B on AppleAns.sys!)
    s_root = _parse_xml(mau.render_autounattend_xml(boot_profile="security_nv2", whql_signed=False))
    s_spec = "\n".join(_all_run_sync_paths(s_root, "specialize"))
    s_fl = "\n".join(_all_first_logon_cmds(s_root))
    assert "BootProfile /t REG_SZ /d SecurityDevNV2" in s_spec
    assert "EnforceHypervisorOff /t REG_DWORD /d 0" in s_spec
    assert "WinFlags /t REG_SZ /d 0x00000007f3cf13bf" in s_spec
    assert "bcdedit /set hypervisorlaunchtype auto" in s_fl
    assert "bcdedit /set vsmlaunchtype off" in s_fl
    assert "bcdedit /set testsigning on" in s_fl

    # Profile B: security_nv2 WITH WHQL
    sw_root = _parse_xml(mau.render_autounattend_xml(boot_profile="security_nv2", whql_signed=True))
    sw_fl = "\n".join(_all_first_logon_cmds(sw_root))
    assert "bcdedit /set hypervisorlaunchtype auto" in sw_fl
    assert "bcdedit /set vsmlaunchtype auto" in sw_fl
    assert "bcdedit /set testsigning off" in sw_fl
    assert "bcdedit /set nointegritychecks off" in sw_fl


def test_dynamic_image_index_and_wim_xml_selector() -> None:
    default_root = _parse_xml(mau.render_autounattend_xml())
    assert _find_text(default_root, './/u:InstallFrom/u:MetaData/u:Key') == "/IMAGE/INDEX"
    assert _find_text(default_root, './/u:InstallFrom/u:MetaData/u:Value') == "1"

    idx6_root = _parse_xml(mau.render_autounattend_xml(image_index=6))
    assert _find_text(idx6_root, './/u:InstallFrom/u:MetaData/u:Value') == "6"

    auto_root = _parse_xml(mau.render_autounattend_xml(image_index=None))
    assert auto_root.find('.//u:InstallFrom', NS) is None

    named_root = _parse_xml(mau.render_autounattend_xml(edition_name="Windows 11 Pro"))
    assert _find_text(named_root, './/u:InstallFrom/u:MetaData/u:Key') == "/IMAGE/NAME"
    assert _find_text(named_root, './/u:InstallFrom/u:MetaData/u:Value') == "Windows 11 Pro"

    with pytest.raises(ValueError):
        mau.render_autounattend_xml(image_index=0)

    sample_wim = """<WIM>
      <IMAGE INDEX="1"><NAME>Windows 11 Home</NAME></IMAGE>
      <IMAGE INDEX="6"><NAME>Windows 11 Pro</NAME></IMAGE>
    </WIM>"""
    assert mau.select_image_index_from_wim_xml(sample_wim, "Windows 11 Pro") == 6
    assert mau.select_image_index_from_wim_xml(sample_wim, "NonExistent Edition") == 1


def test_logon_count_capped_and_command_lengths_under_limit() -> None:
    with pytest.raises(ValueError):
        mau.render_autounattend_xml(logon_count=99)
    with pytest.raises(ValueError):
        mau.render_autounattend_xml(logon_count=0)

    for profile in ("gaming_wx", "security_nv2"):
        root = _parse_xml(mau.render_autounattend_xml(boot_profile=profile, logon_count=1))
        assert _find_text(root, './/u:AutoLogon/u:LogonCount') == "1"
        for pass_name in ("windowsPE", "specialize"):
            for cmd in _all_run_sync_paths(root, pass_name):
                assert len(cmd) <= mau.MAX_UNATTEND_CMD_LEN, f"{pass_name} cmd too long ({len(cmd)}): {cmd}"
        for cmd in _all_first_logon_cmds(root):
            assert len(cmd) <= mau.MAX_UNATTEND_CMD_LEN, f"FirstLogon cmd too long ({len(cmd)}): {cmd}"


def test_cli_xml_only_roundtrip(tmp_path: Path) -> None:
    out_xml = tmp_path / "custom_unattend.xml"
    rc = mau.main(
        [
            "--xml-only",
            "--xml-copy",
            str(out_xml),
            "--username",
            "player1",
            "--display-name",
            "Player One",
            "--password",
            "MyPass123",
            "--computer-name",
            "ASIWIN-M4AIR",
            "--locale",
            "ru-RU",
            "--keyboard-layout",
            "0409:00000409;0419:00000419",
            "--boot-profile",
            "security_nv2",
            "--image-index",
            "6",
            "--no-shutdown",
        ]
    )
    assert rc == 0
    xml_text = out_xml.read_text(encoding="utf-8")
    root = _parse_xml(xml_text)
    assert _find_text(root, './/u:LocalAccount/u:Name') == "player1"
    assert _find_text(root, './/u:LocalAccount/u:DisplayName') == "Player One"
    assert _find_text(root, './/u:InstallFrom/u:MetaData/u:Value') == "6"
    assert _find_text(root, './/u:AutoLogon/u:LogonCount') == "1"
    assert "shutdown /s" not in xml_text


# ---------------------------------------------------------------------------
# 6. Companion PowerShell Runtime Scripts Hygiene & Contract Checks
# ---------------------------------------------------------------------------

@pytest.mark.parametrize(
    "rel_path",
    [
        "tools/wdk_build/harden_windows_update.ps1",
        "tools/wdk_build/asiwin_diag_bundle.ps1",
        "tools/wdk_build/asiwin_profile_switch.ps1",
    ],
)
def test_powershell_scripts_are_pure_ascii_for_ps51_locale_safety(rel_path: str) -> None:
    p = REPO_ROOT / rel_path
    assert p.is_file(), f"Missing script {rel_path}"
    raw = p.read_bytes()
    body = raw[3:] if raw.startswith(b"\xef\xbb\xbf") else raw
    non_ascii = [b for b in body if b >= 0x80]
    assert not non_ascii, f"{rel_path} contains non-ASCII bytes that break PS 5.1 under CP1251/CP1252"


def test_harden_windows_update_dual_profile_and_logging_contracts() -> None:
    txt = (REPO_ROOT / "tools/wdk_build/harden_windows_update.ps1").read_text(encoding="utf-8-sig")
    assert 'ValidateSet("GamingThinEL2", "SecurityDevNV2")' in txt
    assert '[Parameter(Mandatory = $false, ParameterSetName = "Online")]' in txt
    assert "0x0000000793cf13bf" in txt
    assert "0x00000007f3cf13bf" in txt
    assert "{asiwin-thin-el2}" in txt
    assert "PreventDeviceEncryption" in txt
    assert "250000f0" in txt and "250000f4" in txt
    assert "nointegritychecks" in txt
    assert "C:\\Windows\\Logs\\AsiWinBootGuard.log" in txt
    # Never discard schtasks / AsiWinBootGuard errors to >nul 2>&1
    assert ">nul 2>&1" not in txt


def test_diag_bundle_privacy_and_collection_contracts() -> None:
    txt = (REPO_ROOT / "tools/wdk_build/asiwin_diag_bundle.ps1").read_text(encoding="utf-8-sig")
    assert "[switch]$Anonymize = $true" in txt
    assert "last_crash.bin" in txt
    assert "boot.cfg" in txt
    assert "boot_slots.json" in txt
    assert "health_report.json" in txt
    assert "AsiWinBootGuard.log" in txt
    assert "Minidump" in txt
    assert "MSFT0101" in txt
    assert "Confirm-SecureBootUEFI" in txt
    assert "Get-Tpm" in txt
    assert "manage-bde.exe -status" in txt
    # Strictly forbid any live invocation of manage-bde with -protectors or -get
    for line in txt.splitlines():
        stripped = line.strip()
        if "& manage-bde" in stripped.lower():
            assert "-protectors" not in stripped.lower()
            assert "-get" not in stripped.lower()
            assert "-status" in stripped.lower()


def test_profile_switch_contracts() -> None:
    txt = (REPO_ROOT / "tools/wdk_build/asiwin_profile_switch.ps1").read_text(encoding="utf-8-sig")
    assert 'ValidateSet("GamingThinEL2", "SecurityDevNV2")' in txt
    assert "[switch]$Status" in txt
    assert "[switch]$DryRun" in txt
    assert "[switch]$WhqlSigned" in txt
    assert "0x0000000793cf13bf" in txt
    assert "0x00000007f3cf13bf" in txt
    assert "boot.cfg.tmp" in txt
    assert "{asiwin-thin-el2}" in txt
    assert '"-protectors", "-disable", "C:", "-RebootCount", "1"' in txt
    assert "harden_windows_update.ps1" in txt
