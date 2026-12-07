#!/usr/bin/env python3
r"""
Generate an ARM64 Windows 11 unattended installation answer file (autounattend.xml)
plus desktop serial beacon helper scripts and package them into
/Volumes/w11-dev/images/autounattend.iso.

Verified structure for Windows 11 ARM64 build 26300_9457:
  - Windows 11 ARM64 LabConfig bypasses (TPM, SecureBoot, RAM, CPU, Storage)
  - Auto-wipe Disk 0 GPT: 260 MB EFI (FAT32) + 16 MB MSR + Primary NTFS (C:)
  - Auto-select Image Index 3 (Windows 11 Pro) with matching Microsoft KMS setup key
  - en-US locale & keyboard (0409:00000409)
  - Local Administrator account `asiwin` / `asiwin` with AutoLogon + OOBE bypass
  - Short (< 200 char) FirstLogonCommands (strictly within Windows Unattend's
    259-character SynchronousCommand CommandLine limit):
      * bcdedit /set testsigning on
      * bcdedit /debug on
      * bcdedit /dbgsettings serial debugport:1 baudrate:115200
      * Copy asiwin-beacon.{cmd,ps1} from UNATTEND media to C:\ and register Run key
      * Emit ASIWIN_DESKTOP_READY to COM1 / all COM ports and C:\asiwin-ok.txt
      * Clean ACPI shutdown after 25s desktop soak so base qcow2 flushes cleanly
"""
from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path
from xml.sax.saxutils import escape

DEFAULT_OUT_ISO = Path("/Volumes/w11-dev/images/autounattend.iso")
DEFAULT_XML_COPY = Path(__file__).resolve().parent / "autounattend.xml"

EDITION_KEYS = {
    1: "YTMG3-N6DKC-DKB77-7M9GH-8HVX7",  # Windows 11 Home
    2: "BT79Q-G7N6G-PGBYW-4YWX6-6F4BT",  # Windows 11 Home Single Language
    3: "W269N-WFGWX-YVC9B-4J6C9-T83GX",  # Windows 11 Pro
}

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


def render_autounattend_xml(
    *,
    image_index: int = 3,
    locale: str = "en-US",
    input_locale: str = "0409:00000409",
    username: str = "asiwin",
    password: str = "asiwin",
    computer_name: str = "ASIWIN-VM",
    shutdown_delay: int = 25,
    shutdown_after_install: bool = True,
) -> str:
    product_key = EDITION_KEYS.get(image_index, "")

    lab_cmds = []
    for order, gate in enumerate(LAB_GATES, start=1):
        lab_cmds.append(
            f'        <RunSynchronousCommand wcm:action="add">\n'
            f"          <Order>{order}</Order>\n"
            f"          <Description>LabConfig {gate}</Description>\n"
            f"          <Path>reg.exe add HKLM\\SYSTEM\\Setup\\LabConfig /v {gate} /t REG_DWORD /d 1 /f</Path>\n"
            f"        </RunSynchronousCommand>"
        )

    product_key_block = ""
    if product_key:
        product_key_block = (
            "        <ProductKey>\n"
            f"          <Key>{escape(product_key)}</Key>\n"
            "          <WillShowUI>OnError</WillShowUI>\n"
            "        </ProductKey>\n"
        )

    first_logon_specs: list[tuple[str, str]] = [
        ("Enable test signing", "cmd /c bcdedit /set testsigning on"),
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
        if len(cmdline) > 250:
            raise ValueError(f"FirstLogonCommand #{order} exceeds 250 chars ({len(cmdline)}): {cmdline}")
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
      <SetupUILanguage>
        <UILanguage>{escape(locale)}</UILanguage>
      </SetupUILanguage>
      <InputLocale>{escape(input_locale)}</InputLocale>
      <SystemLocale>{escape(locale)}</SystemLocale>
      <UILanguage>{escape(locale)}</UILanguage>
      <UserLocale>{escape(locale)}</UserLocale>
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
          <InstallFrom>
            <MetaData wcm:action="add">
              <Key>/IMAGE/INDEX</Key>
              <Value>{image_index}</Value>
            </MetaData>
          </InstallFrom>
          <InstallTo>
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
        <RunSynchronousCommand wcm:action="add">
          <Order>1</Order>
          <Description>Allow local account OOBE without network</Description>
          <Path>reg.exe add HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\OOBE /v BypassNRO /t REG_DWORD /d 1 /f</Path>
        </RunSynchronousCommand>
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
      <InputLocale>{escape(input_locale)}</InputLocale>
      <SystemLocale>{escape(locale)}</SystemLocale>
      <UILanguage>{escape(locale)}</UILanguage>
      <UserLocale>{escape(locale)}</UserLocale>
    </component>

    <component name="Microsoft-Windows-Shell-Setup"
               processorArchitecture="arm64"
               publicKeyToken="31bf3856ad364e35"
               language="neutral"
               versionScope="nonSxS"
               xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
      <OOBE>
        <HideEULAPage>true</HideEULAPage>
        <HideOnlineAccountScreens>true</HideOnlineAccountScreens>
        <HideWirelessSetupInOOBE>true</HideWirelessSetupInOOBE>
        <HideLocalAccountScreen>true</HideLocalAccountScreen>
        <ProtectYourPC>3</ProtectYourPC>
      </OOBE>

      <UserAccounts>
        <LocalAccounts>
          <LocalAccount wcm:action="add">
            <Name>{escape(username)}</Name>
            <Group>Administrators</Group>
            <DisplayName>{escape(username)}</DisplayName>
            <Password>
              <Value>{escape(password)}</Value>
              <PlainText>true</PlainText>
            </Password>
          </LocalAccount>
        </LocalAccounts>
      </UserAccounts>

      <AutoLogon>
        <Enabled>true</Enabled>
        <LogonCount>99</LogonCount>
        <Username>{escape(username)}</Username>
        <Password>
          <Value>{escape(password)}</Value>
          <PlainText>true</PlainText>
        </Password>
      </AutoLogon>

      <FirstLogonCommands>
{chr(10).join(first_logon_xml)}
      </FirstLogonCommands>
    </component>
  </settings>

</unattend>
"""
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


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Generate ARM64 autounattend.xml and build /Volumes/w11-dev/images/autounattend.iso"
    )
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT_ISO, help="Output ISO path")
    ap.add_argument("--xml-copy", type=Path, default=DEFAULT_XML_COPY, help="Save a readable copy of autounattend.xml")
    ap.add_argument("--index", type=int, default=3, help="WIM image index (1=Home, 3=Pro; default 3)")
    ap.add_argument("--locale", default="en-US", help="Locale (default en-US)")
    ap.add_argument("--username", default="asiwin", help="Local admin username (default asiwin)")
    ap.add_argument("--password", default="asiwin", help="Local admin password (default asiwin)")
    ap.add_argument("--shutdown-delay", type=int, default=25, help="Desktop soak seconds before clean shutdown")
    ap.add_argument("--no-shutdown", action="store_true", help="Do not power off automatically after FirstLogon")
    args = ap.parse_args()

    xml_text = render_autounattend_xml(
        image_index=args.index,
        locale=args.locale,
        username=args.username,
        password=args.password,
        shutdown_delay=args.shutdown_delay,
        shutdown_after_install=not args.no_shutdown,
    )
    iso_path = build_iso(xml_text, args.out, xml_copy=args.xml_copy)
    size = iso_path.stat().st_size
    print(f"Created {iso_path} ({size} bytes) [image_index={args.index}, user={args.username}]")
    print(f"Saved XML copy: {args.xml_copy}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
