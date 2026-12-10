#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Comprehensive unit tests for `tools/asiwin_win_ctl.py` (`push-boot`, port discovery)
and `tools/dev_driver_cycle.py` (all 12+ drivers, `--profile`/`--soc`, M4 crash triage).
"""
from __future__ import annotations

import hashlib
import json
import re
import struct
import sys
from pathlib import Path
from typing import Any
from unittest import mock

import pytest

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import asiwin_win_ctl as ctl  # noqa: E402
import dev_driver_cycle as cycle  # noqa: E402


# ============================================================================
# Fake Guest VLink Client for Deterministic `push-boot` Testing
# ============================================================================


class FakePushBootGuest:
    """Stateful Windows / WinPE guest simulator for `push_boot()` tests."""

    def __init__(
        self,
        *,
        is_winpe: bool = False,
        c_writable: bool = True,
        x_writable: bool = True,
        already_mounted_drive: str | None = None,
        already_mounted_label: str = "WINESP",
        mountvol_mode: str = "winesp",  # "winesp" | "other_efi" | "fail"
        powershell_available: bool = True,
        powershell_finds_winesp: bool = True,
        diskpart_has_winesp: bool = True,
        initial_winesp_files: dict[str, bytes] | None = None,
        corrupt_new_sha256: bool = False,
        corrupt_final_sha256: bool = False,
    ) -> None:
        self.is_winpe = is_winpe
        self.c_writable = c_writable
        self.x_writable = x_writable
        self.mounted_drive: str | None = already_mounted_drive
        self.already_mounted_label = already_mounted_label
        self.mountvol_mode = mountvol_mode
        self.powershell_available = powershell_available
        self.powershell_finds_winesp = powershell_finds_winesp
        self.diskpart_has_winesp = diskpart_has_winesp
        self.corrupt_new_sha256 = corrupt_new_sha256
        self.corrupt_final_sha256 = corrupt_final_sha256

        # Store paths normalized to lowercase keys for Windows case-insensitivity
        self.staging_files: dict[str, bytes] = {}
        self.winesp_files: dict[str, bytes] = {}
        for rel, data in (initial_winesp_files or {}).items():
            self.winesp_files[rel.replace("/", "\\").lstrip("\\").lower()] = bytes(data)

        self.exec_log: list[str] = []
        self.uploaded: list[tuple[str, str, int]] = []
        self.reboot_cmds: list[str] = []

    def _split_winesp(self, path: str) -> str | None:
        if not self.mounted_drive:
            return None
        prefix = f"{self.mounted_drive.lower()}\\"
        norm = path.strip('"').replace("/", "\\")
        if norm.lower().startswith(prefix):
            return norm[len(prefix) :].lower()
        return None

    def _read_guest_file(self, path: str) -> bytes | None:
        rel = self._split_winesp(path)
        if rel is not None:
            return self.winesp_files.get(rel)
        return self.staging_files.get(path.strip('"').lower())

    def _write_guest_file(self, path: str, data: bytes) -> None:
        rel = self._split_winesp(path)
        if rel is not None:
            self.winesp_files[rel] = bytes(data)
        else:
            self.staging_files[path.strip('"').lower()] = bytes(data)

    def _delete_guest_file(self, path: str) -> None:
        rel = self._split_winesp(path)
        if rel is not None:
            self.winesp_files.pop(rel, None)
        else:
            self.staging_files.pop(path.strip('"').lower(), None)

    def upload_file(
        self,
        local_path: Path,
        remote_path: str,
        chunk_size: int = ctl.VLINK_DEFAULT_CHUNK,
        progress_cb: Any = None,
    ) -> dict[str, Any]:
        data = Path(local_path).read_bytes()
        self.staging_files[remote_path.lower()] = data
        self.uploaded.append((local_path.name, remote_path, len(data)))
        if progress_cb:
            progress_cb(len(data), len(data), 0.1)
        return {
            "remote_path": remote_path,
            "bytes_written": len(data),
            "crc32": ctl.crc32_bytes(data),
            "chunks": 1,
            "elapsed_s": 0.1,
            "kib_per_sec": 1024.0,
        }

    def exec(self, command: str, timeout_ms: int = 60000) -> dict[str, Any]:
        self.exec_log.append(command)

        # 1. Guest staging directory / WinPE probe
        if "IS_WINPE=1" in command and "WRITABLE=" in command:
            lines = [f"IS_WINPE={1 if self.is_winpe else 0}"]
            if self.c_writable:
                lines.append("WRITABLE=C:\\AsiWinStage")
            if self.x_writable:
                lines.append("WRITABLE=X:\\Temp")
            return {"exit_code": 0, "output": "\r\n".join(lines) + "\r\n", "timed_out": False}

        # 2. Check if drive already mounted
        m_exist = re.match(r'^if exist "([A-Z]:)\\" \(echo ALREADY_MOUNTED=1', command)
        if m_exist:
            drv = m_exist.group(1)
            if self.mounted_drive and self.mounted_drive.upper() == drv.upper():
                out = f"ALREADY_MOUNTED=1\r\n Volume in drive {drv[0]} is {self.already_mounted_label}\r\n"
                if any(k.startswith("m1n1\\") for k in self.winesp_files):
                    out += "HAS_M1N1=1\r\n"
                return {"exit_code": 0, "output": out, "timed_out": False}
            return {"exit_code": 0, "output": "ALREADY_MOUNTED=0\r\n", "timed_out": False}

        # 3. mountvol <drv> /S
        m_mvs = re.match(r"^mountvol ([A-Z]:) /S", command)
        if m_mvs:
            drv = m_mvs.group(1)
            if self.mountvol_mode == "winesp":
                self.mounted_drive = drv
                return {
                    "exit_code": 0,
                    "output": f"MOUNTVOL_OK=1\r\n Volume in drive {drv[0]} is WINESP\r\n",
                    "timed_out": False,
                }
            if self.mountvol_mode == "other_efi":
                self.mounted_drive = drv
                return {
                    "exit_code": 0,
                    "output": f"MOUNTVOL_OK=1\r\n Volume in drive {drv[0]} is APPLE_EFI\r\nHAS_EFI=1\r\n",
                    "timed_out": False,
                }
            return {"exit_code": 1, "output": "The parameter is incorrect.\r\n", "timed_out": False}

        # 4. mountvol <drv> /D
        m_mvd = re.match(r"^mountvol ([A-Z]:) /D$", command)
        if m_mvd:
            drv = m_mvd.group(1)
            if self.mounted_drive and self.mounted_drive.upper() == drv.upper():
                self.mounted_drive = None
                return {"exit_code": 0, "output": "", "timed_out": False}
            return {"exit_code": 1, "output": "The system cannot find the file specified.\r\n", "timed_out": False}

        # 5. PowerShell Volume/Partition query + assign OR Write-VolumeCache
        if command.startswith("powershell "):
            if not self.powershell_available:
                return {
                    "exit_code": 9009,
                    "output": "'powershell' is not recognized as an internal or external command.\r\n",
                    "timed_out": False,
                }
            if "Write-VolumeCache" in command:
                return {"exit_code": 0, "output": "", "timed_out": False}
            if "PS_MOUNTED=" in command:
                if not self.powershell_finds_winesp:
                    return {"exit_code": 2, "output": "PS_NOT_FOUND=1\r\n", "timed_out": False}
                m_drv = re.search(r"PS_MOUNTED=([A-Z]:)", command)
                drv = m_drv.group(1) if m_drv else "S:"
                self.mounted_drive = drv
                return {"exit_code": 0, "output": f"PS_MOUNTED={drv}\r\n", "timed_out": False}

        # 6. diskpart list volume / assign letter / remove letter
        if "diskpart /s" in command:
            if "list volume" in command:
                if self.diskpart_has_winesp:
                    out = (
                        "  Volume ###  Ltr  Label        Fs     Type        Size     Status     Info\r\n"
                        "  ----------  ---  -----------  -----  ----------  -------  ---------  --------\r\n"
                        "  Volume 0     C   WIN11        NTFS   Partition    200 GB  Healthy    Boot\r\n"
                        "  Volume 1         WINESP       FAT32  Partition    300 MB  Healthy    System\r\n"
                    )
                else:
                    out = (
                        "  Volume ###  Ltr  Label        Fs     Type        Size     Status     Info\r\n"
                        "  ----------  ---  -----------  -----  ----------  -------  ---------  --------\r\n"
                        "  Volume 0     C   WIN11        NTFS   Partition    200 GB  Healthy    Boot\r\n"
                    )
                return {"exit_code": 0, "output": out, "timed_out": False}
            m_assign = re.search(r"assign letter=([A-Z])", command)
            if m_assign:
                self.mounted_drive = f"{m_assign.group(1)}:"
                return {
                    "exit_code": 0,
                    "output": "DiskPart successfully assigned the drive letter or mount point.\r\n",
                    "timed_out": False,
                }
            m_rm = re.search(r"remove letter=([A-Z])", command)
            if m_rm:
                if self.mounted_drive == f"{m_rm.group(1)}:":
                    self.mounted_drive = None
                return {
                    "exit_code": 0,
                    "output": "DiskPart successfully removed the drive letter or mount point.\r\n",
                    "timed_out": False,
                }

        # 7. Backup existing target -> .bak
        m_bak = re.match(
            r'^if exist "([^"]+)" \(copy /b /y "([^"]+)" "([^"]+)" && echo BACKUP_CREATED=1\)',
            command,
        )
        if m_bak:
            src_p, _, dst_p = m_bak.groups()
            existing = self._read_guest_file(src_p)
            if existing is not None:
                self._write_guest_file(dst_p, existing)
                return {"exit_code": 0, "output": "        1 file(s) copied.\r\nBACKUP_CREATED=1\r\n", "timed_out": False}
            return {"exit_code": 0, "output": "BACKUP_CREATED=0\r\n", "timed_out": False}

        # 8. Copy (with optional mkdir)
        m_cp = re.search(r'copy /b /y "([^"]+)" "([^"]+)"$', command)
        if m_cp:
            src_p, dst_p = m_cp.groups()
            data = self._read_guest_file(src_p)
            if data is None:
                return {"exit_code": 1, "output": "The system cannot find the file specified.\r\n", "timed_out": False}
            self._write_guest_file(dst_p, data)
            return {"exit_code": 0, "output": "        1 file(s) copied.\r\n", "timed_out": False}

        # 9. Verify size + certutil SHA256
        m_ver = re.search(r'certutil -hashfile "([^"]+)" SHA256', command)
        if m_ver:
            target_p = m_ver.group(1)
            data = self._read_guest_file(target_p)
            if data is None:
                return {"exit_code": 1, "output": "CertUtil: -hashfile command FAILED\r\n", "timed_out": False}
            digest = hashlib.sha256(data).hexdigest()
            if target_p.lower().endswith(".new") and self.corrupt_new_sha256:
                digest = "0" * 64
            elif not target_p.lower().endswith(".new") and self.corrupt_final_sha256:
                digest = "f" * 64
            out = (
                f"SIZE={len(data)}\r\n"
                f"SHA256 hash of {target_p}:\r\n"
                f"{digest}\r\n"
                f"CertUtil: -hashfile command completed successfully.\r\n"
            )
            return {"exit_code": 0, "output": out, "timed_out": False}

        # 10. Atomic move
        m_mv = re.match(r'^move /y "([^"]+)" "([^"]+)"$', command)
        if m_mv:
            src_p, dst_p = m_mv.groups()
            data = self._read_guest_file(src_p)
            if data is None:
                return {"exit_code": 1, "output": "The system cannot find the file specified.\r\n", "timed_out": False}
            self._write_guest_file(dst_p, data)
            self._delete_guest_file(src_p)
            return {"exit_code": 0, "output": "        1 file(s) moved.\r\n", "timed_out": False}

        # 11. Delete temp / stale files
        m_del = re.match(r'^del /f /q "([^"]+)"', command)
        if m_del:
            self._delete_guest_file(m_del.group(1))
            return {"exit_code": 0, "output": "", "timed_out": False}

        # 12. Reboot commands
        if command in ("shutdown /r /t 2", "wpeutil reboot"):
            self.reboot_cmds.append(command)
            return {"exit_code": 0, "output": "Reboot initiated.\r\n", "timed_out": False}

        return {"exit_code": 1, "output": f"UNHANDLED: {command}\r\n", "timed_out": False}


class WireLoopbackPushBootTransport:
    """In-memory VLNK framed wire transport backed by FakePushBootGuest for full end-to-end framing tests."""

    def __init__(self, guest: FakePushBootGuest) -> None:
        self.guest = guest
        self._rx = bytearray()
        self._tx = bytearray()

    def write(self, data: bytes) -> int:
        self._rx.extend(data)
        self._process()
        return len(data)

    def read(self, n: int) -> bytes:
        if not self._tx:
            return b""
        take = min(n, len(self._tx))
        out = bytes(self._tx[:take])
        del self._tx[:take]
        return out

    def close(self) -> None:
        pass

    def __enter__(self) -> "WireLoopbackPushBootTransport":
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def _reply(self, cmd: int, seq: int, payload: bytes, err: bool = False) -> None:
        rcmd = (ctl.VLINK_RESP_ERR_BIT if err else ctl.VLINK_RESP_OK_BIT) | cmd
        self._tx.extend(ctl.pack_frame(rcmd, seq, payload))

    def _process(self) -> None:
        while len(self._rx) >= ctl.VLINK_HDR_SIZE:
            _, cmd, seq, plen, _ = struct.unpack_from(ctl.VLINK_HDR_FMT, self._rx, 0)
            if len(self._rx) < ctl.VLINK_HDR_SIZE + plen:
                return
            raw = bytes(self._rx[: ctl.VLINK_HDR_SIZE + plen])
            del self._rx[: ctl.VLINK_HDR_SIZE + plen]
            frame = ctl.unpack_frame(raw)

            if frame.cmd == ctl.VLINK_CMD_EXEC:
                _, cmd_len = struct.unpack_from("<II", frame.payload, 0)
                cmd_str = frame.payload[8 : 8 + cmd_len].decode("utf-8")
                res = self.guest.exec(cmd_str)
                out_b = res["output"].encode("utf-8")
                rc_u32 = struct.unpack("<I", struct.pack("<i", res["exit_code"]))[0]
                self._reply(ctl.VLINK_CMD_EXEC, frame.seq, struct.pack("<III", rc_u32, 0, len(out_b)) + out_b)
            elif frame.cmd == ctl.VLINK_CMD_UPLOAD:
                flags, want_crc, path_len, data_len = struct.unpack_from("<IIII", frame.payload, 0)
                rpath = frame.payload[16 : 16 + path_len].decode("utf-8")
                data = frame.payload[16 + path_len : 16 + path_len + data_len]
                got_crc = ctl.crc32_bytes(data)
                if got_crc != want_crc:
                    self._reply(ctl.VLINK_CMD_UPLOAD, frame.seq, b"crc mismatch", err=True)
                else:
                    key = rpath.lower()
                    if flags & ctl.VLINK_UPLOAD_FLAG_APPEND:
                        self.guest.staging_files[key] = self.guest.staging_files.get(key, b"") + data
                    else:
                        self.guest.staging_files[key] = bytes(data)
                    self._reply(ctl.VLINK_CMD_UPLOAD, frame.seq, struct.pack("<III", len(data), got_crc, 0))


# ============================================================================
# 1. Port Auto-Discovery & Helper Validation Tests (`asiwin_win_ctl.py`)
# ============================================================================


class TestPortDiscoveryAndHelpers:
    def test_discover_usbmodem_dev_env_override_and_m2_m4_prefixes(
        self, monkeypatch: pytest.MonkeyPatch
    ) -> None:
        # Explicit ASIWIN_VLINK_DEV wins unconditionally
        monkeypatch.setenv("ASIWIN_VLINK_DEV", "/dev/cu.usbmodemCUSTOM0003")
        with mock.patch.object(ctl.glob, "glob", return_value=["/dev/cu.usbmodemOTHER0003"]):
            assert ctl.discover_usbmodem_dev("ASIWIN_VLINK_DEV", "3", "/dev/cu.usbmodemASIWIN0003") == (
                "/dev/cu.usbmodemCUSTOM0003"
            )
            ns = ctl.build_parser().parse_args(["ping"])
            assert ns.dev == "/dev/cu.usbmodemCUSTOM0003"

        monkeypatch.delenv("ASIWIN_VLINK_DEV", raising=False)

        # M2-style serial prefix
        with mock.patch.object(
            ctl.glob,
            "glob",
            return_value=[
                "/dev/cu.usbmodemP_M2AAA01",
                "/dev/cu.usbmodemP_M2AAA02",
                "/dev/cu.usbmodemP_M2AAA03",
            ],
        ):
            assert ctl.discover_usbmodem_dev("ASIWIN_VLINK_DEV", "3", "/dev/cu.usbmodemASIWIN0003") == (
                "/dev/cu.usbmodemP_M2AAA03"
            )

        # M4-style serial prefix alongside an unrelated non-m1n1 usbmodem*3 device
        with mock.patch.object(
            ctl.glob,
            "glob",
            return_value=[
                "/dev/cu.usbmodem0003",
                "/dev/cu.usbmodemM4DEV001",
                "/dev/cu.usbmodemM4DEV003",
            ],
        ):
            assert ctl.discover_usbmodem_dev("ASIWIN_VLINK_DEV", "3", "/dev/cu.usbmodemASIWIN0003") == (
                "/dev/cu.usbmodemM4DEV003"
            )

        # Single port with no sibling 1 still matches cleanly
        with mock.patch.object(ctl.glob, "glob", return_value=["/dev/cu.usbmodemM4ONLY3"]):
            assert ctl.discover_usbmodem_dev("ASIWIN_VLINK_DEV", "3", "/dev/cu.usbmodemASIWIN0003") == (
                "/dev/cu.usbmodemM4ONLY3"
            )

        # No ports -> fallback placeholder
        with mock.patch.object(ctl.glob, "glob", return_value=[]):
            assert ctl.discover_usbmodem_dev("ASIWIN_VLINK_DEV", "3", "/dev/cu.usbmodemASIWIN0003") == (
                "/dev/cu.usbmodemASIWIN0003"
            )

    def test_winesp_target_and_drive_validation(self) -> None:
        assert ctl.normalize_winesp_target("m1n1\\boot.bin") == "m1n1\\boot.bin"
        assert ctl.normalize_winesp_target("boot.bin") == "m1n1\\boot.bin"
        assert ctl.normalize_winesp_target("m1n1") == "m1n1\\boot.bin"
        assert ctl.normalize_winesp_target("boot.wim") == "sources\\boot.wim"
        assert ctl.normalize_winesp_target("winpe") == "sources\\boot.wim"
        assert ctl.normalize_winesp_target("EFI/Boot/bootaa64.efi") == "EFI\\Boot\\bootaa64.efi"

        for bad_target in ("", "..\\evil.bin", "m1n1\\..\\boot.bin", "C:\\m1n1\\boot.bin", "a&b.bin", "a|b"):
            with pytest.raises(ValueError):
                ctl.normalize_winesp_target(bad_target)

        assert ctl.normalize_drive_letter("s") == "S:"
        assert ctl.normalize_drive_letter("S:") == "S:"
        assert ctl.normalize_drive_letter("t:\\") == "T:"

        for bad_drive in ("C:", "X:", "x", "1:", "SS:", ""):
            with pytest.raises(ValueError):
                ctl.normalize_drive_letter(bad_drive)

    def test_parsers_certutil_staging_and_diskpart(self) -> None:
        sample_hash = hashlib.sha256(b"m4-boot-image").hexdigest()
        spaced_hash = " ".join(sample_hash[i : i + 2] for i in range(0, 64, 2))
        assert (
            ctl.parse_certutil_sha256(
                f"SHA256 hash of S:\\m1n1\\boot.bin:\r\n{sample_hash}\r\nCertUtil: completed.\r\n"
            )
            == sample_hash
        )
        assert ctl.parse_certutil_sha256(f"SHA256 hash:\r\n{spaced_hash.upper()}\r\n") == sample_hash
        assert ctl.parse_certutil_sha256("CertUtil: FAILED\r\n") is None
        assert ctl.parse_remote_size("SIZE=1048576\r\n") == 1048576

        # Staging probe prefers C:\AsiWinStage in Windows, X:\Temp in WinPE
        assert ctl.parse_guest_staging_probe("IS_WINPE=0\r\nWRITABLE=C:\\AsiWinStage\r\nWRITABLE=X:\\Temp\r\n") == (
            False,
            "C:\\AsiWinStage",
        )
        assert ctl.parse_guest_staging_probe("IS_WINPE=1\r\nWRITABLE=C:\\AsiWinStage\r\nWRITABLE=X:\\Temp\r\n") == (
            True,
            "X:\\Temp",
        )
        assert ctl.parse_guest_staging_probe("IS_WINPE=1\r\nWRITABLE=X:\\Temp\r\n") == (True, "X:\\Temp")
        with pytest.raises(ctl.VLinkError):
            ctl.parse_guest_staging_probe("IS_WINPE=1\r\n")

        # diskpart volume parser prefers WINESP over generic FAT32 System
        dp_out = (
            "  Volume ###  Ltr  Label        Fs     Type        Size     Status     Info\r\n"
            "  ----------  ---  -----------  -----  ----------  -------  ---------  --------\r\n"
            "  Volume 0     C   WIN11        NTFS   Partition    200 GB  Healthy    Boot\r\n"
            "  Volume 1         APPLE_EFI    FAT32  Partition    100 MB  Healthy    System\r\n"
            "  Volume 2         WINESP       FAT32  Partition    300 MB  Healthy    Hidden\r\n"
        )
        vols = ctl.parse_diskpart_volumes(dp_out)
        assert len(vols) == 3
        chosen = ctl.select_winesp_volume(vols)
        assert chosen is not None
        assert chosen["volume"] == 2
        assert chosen["label"] == "WINESP"
        assert chosen["letter"] == ""


# ============================================================================
# 2. `push-boot` Deployment, Verification, Rollback, WinPE & Reboot Tests
# ============================================================================


class TestPushBoot:
    def test_push_boot_windows_happy_path_with_backup_verify_unmount_and_reboot(
        self, tmp_path: Path
    ) -> None:
        old_boot = b"OLD-M4-BOOT-BIN-v1"
        new_boot = b"NEW-M4-BOOT-BIN-v2-" + bytes(range(256)) * 64
        local_bin = tmp_path / "boot.bin"
        local_bin.write_bytes(new_boot)
        want_sha = hashlib.sha256(new_boot).hexdigest()

        guest = FakePushBootGuest(
            is_winpe=False,
            mountvol_mode="winesp",
            initial_winesp_files={"m1n1\\boot.bin": old_boot},
        )

        report = ctl.push_boot(
            guest,
            local_bin,
            target="m1n1\\boot.bin",
            drive="S:",
            reboot=True,
            timeout_s=120.0,
        )

        assert report["ok"] is True
        assert report["size_bytes"] == len(new_boot)
        assert report["sha256"] == want_sha
        assert report["verified_new_sha256"] == want_sha
        assert report["verified_final_sha256"] == want_sha
        assert report["staging_path"] == "C:\\AsiWinStage\\boot.bin.tmp"
        assert report["final_path"] == "S:\\m1n1\\boot.bin"
        assert report["backup_path"] == "S:\\m1n1\\boot.bin.bak"
        assert report["is_winpe"] is False
        assert report["mounted_by_us"] is True
        assert report["mount_method"] == "mountvol"
        assert report["unmounted"] is True
        assert report["rebooted"] is True
        assert report["reboot_cmd"] == "shutdown /r /t 2"

        # Guest filesystem state after atomic swap + cleanup + unmount
        assert guest.winesp_files["m1n1\\boot.bin"] == new_boot
        assert guest.winesp_files["m1n1\\boot.bin.bak"] == old_boot
        assert "m1n1\\boot.bin.new" not in guest.winesp_files
        assert "c:\\asiwinstage\\boot.bin.tmp" not in guest.staging_files
        assert guest.mounted_drive is None
        assert guest.reboot_cmds == ["shutdown /r /t 2"]
        assert any('certutil -hashfile "S:\\m1n1\\boot.bin.new" SHA256' in c for c in guest.exec_log)
        assert any('certutil -hashfile "S:\\m1n1\\boot.bin" SHA256' in c for c in guest.exec_log)
        assert any('move /y "S:\\m1n1\\boot.bin.new" "S:\\m1n1\\boot.bin"' == c for c in guest.exec_log)
        assert "mountvol S: /D" in guest.exec_log

    def test_push_boot_end_to_end_over_vlnk_wire_protocol_and_cli(
        self, tmp_path: Path, capsys: pytest.CaptureFixture[str]
    ) -> None:
        payload = b"VLNK-FRAMED-BOOT-BIN-" * 400
        local_bin = tmp_path / "m4_boot.bin"
        local_bin.write_bytes(payload)
        guest = FakePushBootGuest(
            is_winpe=False,
            mountvol_mode="winesp",
            initial_winesp_files={"m1n1\\boot.bin": b"PREV-BOOT"},
        )
        wire_tr = WireLoopbackPushBootTransport(guest)

        with mock.patch.object(ctl, "SerialVLinkTransport", return_value=wire_tr):
            rc = ctl.main(
                [
                    "--dev",
                    "/dev/cu.usbmodemM4TEST03",
                    "--json",
                    "push-boot",
                    str(local_bin),
                    "--target",
                    "m1n1\\boot.bin",
                    "--drive",
                    "S:",
                    "--chunk-size",
                    "2048",
                ]
            )

        assert rc == 0
        out = json.loads(capsys.readouterr().out)
        assert out["ok"] is True
        assert out["sha256"] == hashlib.sha256(payload).hexdigest()
        assert out["upload"]["chunks"] > 2
        assert guest.winesp_files["m1n1\\boot.bin"] == payload
        assert guest.winesp_files["m1n1\\boot.bin.bak"] == b"PREV-BOOT"
        assert guest.mounted_drive is None
        assert guest.reboot_cmds == []

    def test_push_boot_winpe_x_temp_fallback_diskpart_and_wpeutil_reboot(
        self, tmp_path: Path
    ) -> None:
        wim_data = b"MSWIM\x00\x00\x00" + b"WINPE-M4-IMAGE-" * 128
        local_wim = tmp_path / "boot.wim"
        local_wim.write_bytes(wim_data)

        guest = FakePushBootGuest(
            is_winpe=True,
            c_writable=False,
            x_writable=True,
            mountvol_mode="fail",
            powershell_available=False,
            diskpart_has_winesp=True,
            initial_winesp_files={},
        )

        report = ctl.push_boot(
            guest,
            local_wim,
            target="sources\\boot.wim",
            drive="S:",
            reboot=True,
        )

        assert report["ok"] is True
        assert report["is_winpe"] is True
        assert report["staging_path"] == "X:\\Temp\\boot.wim.tmp"
        assert report["mount_method"] == "diskpart"
        assert report["mounted_by_us"] is True
        assert report["unmounted"] is True
        assert report["backup_path"] is None
        assert report["rebooted"] is True
        assert report["reboot_cmd"] == "wpeutil reboot"
        assert guest.winesp_files["sources\\boot.wim"] == wim_data
        assert guest.mounted_drive is None
        assert guest.reboot_cmds == ["wpeutil reboot"]
        assert any("diskpart /s" in c and "list volume" in c for c in guest.exec_log)
        assert any("diskpart /s" in c and "assign letter=S" in c for c in guest.exec_log)

    def test_push_boot_non_winesp_mountvol_falls_back_to_powershell_get_partition(
        self, tmp_path: Path
    ) -> None:
        payload = b"BOOT-BIN-PS-MOUNT"
        local_bin = tmp_path / "boot.bin"
        local_bin.write_bytes(payload)

        guest = FakePushBootGuest(
            is_winpe=False,
            mountvol_mode="other_efi",
            powershell_available=True,
            powershell_finds_winesp=True,
        )

        report = ctl.push_boot(guest, local_bin, target="boot.bin", drive="S:", reboot=False)
        assert report["ok"] is True
        assert report["mount_method"] == "powershell"
        assert report["unmounted"] is True
        assert guest.winesp_files["m1n1\\boot.bin"] == payload
        assert guest.mounted_drive is None
        # Verified mountvol /S -> rejected APPLE_EFI -> released via mountvol /D -> mounted via PowerShell -> unmounted via mountvol /D
        assert guest.exec_log.count("mountvol S: /D") == 2
        assert any("Get-Partition" in c and "WINESP" in c for c in guest.exec_log)

    def test_push_boot_sha256_mismatch_on_new_aborts_cleanly_without_touching_target_or_rebooting(
        self, tmp_path: Path
    ) -> None:
        original = b"KNOWN-GOOD-BOOT-BIN"
        local_bin = tmp_path / "boot.bin"
        local_bin.write_bytes(b"CORRUPTED-IN-TRANSIT")

        guest = FakePushBootGuest(
            is_winpe=False,
            mountvol_mode="winesp",
            initial_winesp_files={"m1n1\\boot.bin": original},
            corrupt_new_sha256=True,
        )

        with pytest.raises(ctl.VLinkError, match="SHA-256 mismatch"):
            ctl.push_boot(guest, local_bin, target="m1n1\\boot.bin", drive="S:", reboot=True)

        # Existing boot.bin untouched, .new + staging cleaned, S: unmounted, NO reboot!
        assert guest.winesp_files["m1n1\\boot.bin"] == original
        assert "m1n1\\boot.bin.new" not in guest.winesp_files
        assert "m1n1\\boot.bin.bak" not in guest.winesp_files
        assert "c:\\asiwinstage\\boot.bin.tmp" not in guest.staging_files
        assert guest.mounted_drive is None
        assert guest.reboot_cmds == []
        assert "mountvol S: /D" in guest.exec_log

    def test_push_boot_sha256_mismatch_on_final_rolls_back_from_bak_and_skips_reboot(
        self, tmp_path: Path
    ) -> None:
        original = b"KNOWN-GOOD-BOOT-BIN-BEFORE-SWAP"
        local_bin = tmp_path / "boot.bin"
        local_bin.write_bytes(b"NEW-BOOT-BIN-POST-SWAP-CORRUPT")

        guest = FakePushBootGuest(
            is_winpe=False,
            mountvol_mode="winesp",
            initial_winesp_files={"m1n1\\boot.bin": original},
            corrupt_final_sha256=True,
        )

        with pytest.raises(ctl.VLinkError, match="SHA-256 mismatch"):
            ctl.push_boot(guest, local_bin, target="m1n1\\boot.bin", drive="S:", reboot=True)

        # Rollback restored exact original bytes from .bak, unmounted S:, and did NOT reboot!
        assert guest.winesp_files["m1n1\\boot.bin"] == original
        assert guest.winesp_files["m1n1\\boot.bin.bak"] == original
        assert guest.mounted_drive is None
        assert guest.reboot_cmds == []
        assert any('copy /b /y "S:\\m1n1\\boot.bin.bak" "S:\\m1n1\\boot.bin"' == c for c in guest.exec_log)
        assert "mountvol S: /D" in guest.exec_log

    def test_push_boot_preserves_preexisting_winesp_mount_without_unmounting(
        self, tmp_path: Path
    ) -> None:
        payload = b"PREMOUNTED-WINESP-BOOT"
        local_bin = tmp_path / "boot.bin"
        local_bin.write_bytes(payload)

        guest = FakePushBootGuest(
            is_winpe=False,
            already_mounted_drive="S:",
            already_mounted_label="WINESP",
        )

        report = ctl.push_boot(guest, local_bin, target="m1n1\\boot.bin", drive="S:", reboot=False)
        assert report["ok"] is True
        assert report["mounted_by_us"] is False
        assert report["mount_method"] == "existing"
        assert report["unmounted"] is False
        assert guest.mounted_drive == "S:"
        assert "mountvol S: /D" not in guest.exec_log

    def test_push_boot_rejects_missing_and_empty_files(
        self, tmp_path: Path, capsys: pytest.CaptureFixture[str]
    ) -> None:
        guest = FakePushBootGuest()
        with pytest.raises(FileNotFoundError):
            ctl.push_boot(guest, tmp_path / "does_not_exist.bin")

        empty = tmp_path / "empty.bin"
        empty.write_bytes(b"")
        with pytest.raises(ValueError, match="empty 0-byte"):
            ctl.push_boot(guest, empty)

        wire_tr = WireLoopbackPushBootTransport(guest)
        with mock.patch.object(ctl, "SerialVLinkTransport", return_value=wire_tr):
            rc = ctl.main(["--json", "push-boot", str(empty)])
        assert rc == 1
        err_doc = json.loads(capsys.readouterr().out)
        assert err_doc["ok"] is False
        assert "empty 0-byte" in err_doc["error"]


# ============================================================================
# 3. `dev_driver_cycle.py` Full 12-Driver Catalog & M4 Crash Triage Tests
# ============================================================================


class TestDevDriverCycleCatalogAndProfiles:
    ALL_EXPECTED_DRIVERS = [
        "AppleAns",
        "AppleInput",
        "ApplePower",
        "AppleXhci",
        "AppleAudio",
        "AppleWlanBt",
        "AppleBt",
        "AppleAgx",
        "AppleAgxWddm",
        "AppleCamera",
        "AppleAne",
        "AppleMedia",
    ]

    def test_driver_catalog_and_canonical_names_cover_all_12_drivers(self) -> None:
        for drv in self.ALL_EXPECTED_DRIVERS:
            key = drv.lower()
            assert key in cycle.DRIVER_CATALOG, f"Missing {key} in DRIVER_CATALOG"
            assert key in cycle.CANONICAL_NAMES, f"Missing {key} in CANONICAL_NAMES"
            assert cycle.CANONICAL_NAMES[key] == drv
            assert cycle.normalize_driver_list([drv]) == [drv]
            assert cycle.normalize_driver_list([key]) == [drv]

        # Hyphenated aliases resolve cleanly too
        for alias, expected in [
            ("apple-bt", "AppleBt"),
            ("apple-media", "AppleMedia"),
            ("apple-ane", "AppleAne"),
            ("apple-agx-wddm", "AppleAgxWddm"),
            ("apple-xhci", "AppleXhci"),
            ("asiwin-agent", "AsiWinAgent"),
        ]:
            assert cycle.normalize_driver_list([alias]) == [expected]

        # Comma-separated full stack normalization preserves order
        assert cycle.normalize_driver_list([",".join(self.ALL_EXPECTED_DRIVERS)]) == self.ALL_EXPECTED_DRIVERS

        # Auto deploy mode: AppleAns -> vhdx; all other 11 drivers -> hotswap
        assert cycle.resolve_deploy_mode("auto", ["AppleAns"]) == "vhdx"
        for non_boot in [d for d in self.ALL_EXPECTED_DRIVERS if d != "AppleAns"]:
            assert cycle.resolve_deploy_mode("auto", [non_boot]) == "hotswap"

    def test_new_drivers_hotswap_end_to_end_including_companion_dll(self, tmp_path: Path) -> None:
        new_drivers = ["AppleBt", "AppleMedia", "AppleAne", "AppleAgxWddm", "AppleXhci"]
        for drv in new_drivers:
            d = tmp_path / drv
            d.mkdir(parents=True)
            (d / f"{drv}.sys").write_bytes(b"SYS")
            (d / f"{drv}.inf").write_text("[Version]\n", encoding="utf-8")
            (d / f"{drv}.cat").write_bytes(b"CAT")
        # Companion user-mode MFT DLL for AppleMedia
        (tmp_path / "AppleMedia" / "AppleMediaMft.dll").write_bytes(b"DLL")

        uploaded: list[tuple[str, str]] = []
        exec_log: list[str] = []

        class _FakeCtl:
            def ping(self, timeout_s: float = 5.0) -> dict[str, Any]:
                return {"hostname": "M4-WIN11", "safeboot": 0}

            def upload_file(self, local_path: Path, remote_path: str) -> dict[str, Any]:
                uploaded.append((local_path.name, remote_path))
                return {"remote_path": remote_path, "bytes_written": local_path.stat().st_size, "crc32": 0x11223344}

            def exec(self, command: str, timeout_ms: int = 60000) -> dict[str, Any]:
                exec_log.append(command)
                if "asiwin_diag.exe" in command:
                    return {"exit_code": 0, "output": "[PASS] All hardware checks passed\n", "timed_out": False}
                return {"exit_code": 0, "output": "OK\n", "timed_out": False}

        orch = cycle.DriverCycleOrchestrator(
            drivers=new_drivers,
            mode="auto",
            profile="mac16_13",
            signed_root=tmp_path,
            skip_unit_tests=True,
            cmd_runner=lambda _cmd, _cwd: (0, "OK"),
            client_factory=lambda _dev: _FakeCtl(),
            sleep_fn=lambda _s: None,
        )
        rep = orch.run()
        assert rep["ok"] is True
        assert rep["mode"] == "hotswap"
        assert rep["profile"] == "mac16_13"
        # 5 drivers * 3 files (.sys/.inf/.cat) + 1 companion AppleMediaMft.dll = 16 uploaded files
        assert len(uploaded) == 16
        assert ("AppleMediaMft.dll", "C:\\AsiWinStage\\AppleMedia\\AppleMediaMft.dll") in uploaded
        for drv in new_drivers:
            assert any(f'pnputil /add-driver "C:\\AsiWinStage\\{drv}\\{drv}.inf" /install' == c for c in exec_log)

    def test_attempt_crash_triage_passes_profile_all_cpus_and_hw30_for_30bit_profiles(self) -> None:
        for kw, expected_profile in [
            ({"profile": "mac16_13"}, "mac16_13"),
            ({"profile": "Mac16,13"}, "mac16_13"),
            ({"profile": "t8132"}, "t8132"),
            ({"profile": "t6041"}, "t6041"),
            ({"soc": "t6041"}, "t6041"),
        ]:
            seen_cmds: list[list[str]] = []

            def runner(cmd: list[str], cwd: Path | None) -> tuple[int, str]:
                seen_cmds.append(cmd)
                return 0, json.dumps({"bugcheck": "0x0000007B", "cpus": 10})

            orch = cycle.DriverCycleOrchestrator(
                drivers=["AppleAns"],
                proxy_dev="/dev/cu.usbmodemM4TEST01",
                cmd_runner=runner,
                **kw,
            )
            triage = orch._attempt_crash_triage()
            assert triage == {"bugcheck": "0x0000007B", "cpus": 10}
            assert len(seen_cmds) == 1
            cmd = seen_cmds[0]
            assert cmd[1].endswith("bringup/m2_win_inspect.py")
            assert "--dev" in cmd and cmd[cmd.index("--dev") + 1] == "/dev/cu.usbmodemM4TEST01"
            assert "--crash-triage" in cmd
            assert "--all-cpus" in cmd
            assert "--profile" in cmd and cmd[cmd.index("--profile") + 1] == expected_profile
            assert "--hw30" in cmd
            assert "--json" in cmd
            assert "--no-fb" in cmd

    def test_attempt_crash_triage_m2_and_default_profiles_omit_hw30(self) -> None:
        # Explicit M2 profile passes --profile mac14_2 + --all-cpus, WITHOUT --hw30
        seen_m2: list[list[str]] = []
        orch_m2 = cycle.DriverCycleOrchestrator(
            drivers=["AppleAns"],
            profile="mac14_2",
            cmd_runner=lambda cmd, _cwd: (seen_m2.append(cmd) or (0, '{"ok": true}')),
        )
        assert orch_m2._attempt_crash_triage() == {"ok": True}
        assert "--profile" in seen_m2[0] and seen_m2[0][seen_m2[0].index("--profile") + 1] == "mac14_2"
        assert "--all-cpus" in seen_m2[0]
        assert "--hw30" not in seen_m2[0]

        # Default (no --profile / --soc) preserves legacy M2 usage (no --profile, no --hw30, includes --all-cpus)
        seen_def: list[list[str]] = []
        orch_def = cycle.DriverCycleOrchestrator(
            drivers=["AppleAns"],
            cmd_runner=lambda cmd, _cwd: (seen_def.append(cmd) or (0, '{"ok": true}')),
        )
        assert orch_def._attempt_crash_triage() == {"ok": True}
        assert "--all-cpus" in seen_def[0]
        assert "--profile" not in seen_def[0]
        assert "--hw30" not in seen_def[0]

    def test_cli_parses_profile_soc_and_new_drivers_dry_run(
        self, capsys: pytest.CaptureFixture[str]
    ) -> None:
        ap = cycle.build_parser()
        ns_m4 = ap.parse_args(["--driver", "AppleBt,AppleAne", "--profile", "mac16_13"])
        assert ns_m4.profile == "mac16_13"
        assert ns_m4.soc is None

        ns_soc = ap.parse_args(["--driver", "AppleMedia", "--soc", "t6041"])
        assert ns_soc.soc == "t6041"
        assert ns_soc.profile is None

        ns_default = ap.parse_args(["--driver", "ApplePower"])
        assert ns_default.profile is None
        assert ns_default.soc is None

        rc = cycle.main(
            [
                "--driver",
                "AppleBt,AppleMedia,AppleAne,AppleAgxWddm,AppleXhci",
                "--profile",
                "mac16_13",
                "--dry-run",
                "--json",
            ]
        )
        assert rc == 0
        rep = json.loads(capsys.readouterr().out)
        assert rep["ok"] is True
        assert rep["profile"] == "mac16_13"
        assert rep["drivers"] == ["AppleBt", "AppleMedia", "AppleAne", "AppleAgxWddm", "AppleXhci"]
