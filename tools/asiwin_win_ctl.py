#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
AsiWin Live Host <-> Windows 11 ARM64 VLink Controller (`tools/asiwin_win_ctl.py`).

Speaks the length-prefixed "VLNK" framed binary protocol over the EL2 VLink USB-C CDC port
(`/dev/cu.usbmodem*3`) directly to `AsiWinAgent.exe` inside live Windows 11 ARM64.

Wire Protocol ("VLNK", little-endian):
  struct vlink_hdr {
      uint32_t magic;        // 0x4B4E4C56 ("VLNK")
      uint32_t cmd;          // VLINK_CMD_* or (0x80000000|cmd) OK / (0xC0000000|cmd) ERR
      uint32_t seq;          // Monotonic sequence number echoed by agent
      uint32_t payload_len;  // <= 4 MiB
      uint32_t crc32;        // IEEE 802.3 CRC-32 over header[0..16) + payload[0..payload_len)
  };

Subcommands:
  ping         Query hostname, OS build, uptime, SafeBoot status, and VLink status
  exec         Execute a command via cmd.exe /c and return exit code + stdout/stderr
  upload       Upload a local file to Windows with per-chunk + read-back CRC-32 verification
  download     Download a file from Windows with per-chunk CRC-32 verification
  diag         Run asiwin_diag.exe --all (+ optional pnputil problem check) and collect report
  swap-driver  Upload & install a signed ARM64 driver package (.sys/.inf/.cat) via pnputil
  push-boot    Atomically deploy boot.bin / boot.wim / WINESP payload with SHA-256 verification
  test-vhdx    Create/mount a 1-shot Differencing VHDX, optionally inject driver, set bootsequence
  rollback     Clear bootsequence / remove staged driver / restore Golden {default} boot entry
  sac          Interact with Windows EMS/SAC serial console (/dev/cu.usbmodem*2)
  kd-bridge    Bridge USB-C KD serial port (/dev/cu.usbmodem*2) to local TCP for WinDbg
"""
from __future__ import annotations

import argparse
import glob
import hashlib
import json
import os
import re
import select
import socket
import stat
import struct
import sys
import threading
import time
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable


def discover_usbmodem_dev(env_var: str, suffix: str, fallback: str) -> str:
    """Auto-discover a /dev/cu.usbmodem*<suffix> CDC port across M2 and M4 serial prefixes.

    Honors explicit environment overrides (e.g. ASIWIN_VLINK_DEV) first. When multiple
    USB serial devices end with `suffix`, prefers one paired with a sibling `<prefix>1`
    m1n1 proxy port. Never hardcodes any real device serial number.
    """
    override = os.environ.get(env_var, "").strip()
    if override:
        return override
    all_ports = sorted(glob.glob("/dev/cu.usbmodem*"))
    matches = [p for p in all_ports if p.endswith(suffix)]
    if not matches:
        matches = sorted(glob.glob(f"/dev/cu.usbmodem*{suffix}"))
    if not matches:
        return fallback
    if len(matches) > 1 and suffix != "1" and all_ports:
        port_set = set(all_ports)
        paired = [p for p in matches if f"{p[:-len(suffix)]}1" in port_set]
        if paired:
            return paired[0]
    return matches[0]


DEFAULT_VLINK_DEV = discover_usbmodem_dev("ASIWIN_VLINK_DEV", "3", "/dev/cu.usbmodemASIWIN0003")
DEFAULT_SAC_DEV = discover_usbmodem_dev("ASIWIN_SAC_DEV", "2", "/dev/cu.usbmodemASIWIN0002")
DEFAULT_KD_DEV = discover_usbmodem_dev("ASIWIN_KD_DEV", "2", "/dev/cu.usbmodemASIWIN0002")
DEFAULT_SIGNED_ROOT = Path("/Volumes/w11-dev/drivers-build/wdk-signed")

VLINK_MAGIC = 0x4B4E4C56  # "VLNK" little-endian
VLINK_MAGIC_BYTES = b"VLNK"
VLINK_HDR_FMT = "<5I"
VLINK_HDR_SIZE = struct.calcsize(VLINK_HDR_FMT)  # 20 bytes
VLINK_MAX_PAYLOAD = 4 * 1024 * 1024
VLINK_DEFAULT_CHUNK = 256 * 1024

VLINK_CMD_PING = 0x00000001
VLINK_CMD_EXEC = 0x00000002
VLINK_CMD_UPLOAD = 0x00000003
VLINK_CMD_DOWNLOAD = 0x00000004
VLINK_CMD_REBOOT = 0x00000005

VLINK_RESP_OK_BIT = 0x80000000
VLINK_RESP_ERR_BIT = 0xC0000000

VLINK_EXEC_FLAG_TIMEOUT = 0x00000001
VLINK_EXEC_FLAG_TRUNCATED = 0x00000002

VLINK_UPLOAD_FLAG_APPEND = 0x00000001

VLINK_REBOOT_FLAG_FORCE = 0x00000001
VLINK_REBOOT_FLAG_POWEROFF = 0x00000002


class VLinkError(RuntimeError):
    """Base error for VLink transport or remote agent failures."""


class VLinkProtocolError(VLinkError):
    """Frame synchronization, header, length, or CRC-32 error."""


class VLinkRemoteError(VLinkError):
    """Remote AsiWinAgent returned VLINK_RESP_ERR."""

    def __init__(self, cmd: int, seq: int, message: str):
        super().__init__(f"VLink remote error (cmd=0x{cmd:x}, seq={seq}): {message}")
        self.cmd = cmd
        self.seq = seq
        self.remote_message = message


@dataclass(frozen=True)
class VLinkFrame:
    magic: int
    cmd: int
    seq: int
    payload: bytes
    crc32: int

    @property
    def is_response(self) -> bool:
        return bool(self.cmd & VLINK_RESP_OK_BIT)

    @property
    def is_error(self) -> bool:
        return (self.cmd & VLINK_RESP_ERR_BIT) == VLINK_RESP_ERR_BIT

    @property
    def base_cmd(self) -> int:
        return self.cmd & 0x3FFFFFFF


def assert_safe_tty(device: str) -> str:
    """Allow ONLY /dev/cu.usbmodem* serial TTYs; refuse disks, block devices, and built-in ports."""
    norm = os.path.normpath(device)
    if not norm.startswith("/dev/cu.usbmodem"):
        raise ValueError(
            f"REFUSED unsafe serial device {device!r}: only /dev/cu.usbmodem* USB-C CDC TTYs are allowed"
        )
    name = os.path.basename(norm)
    lower = name.lower()
    if len(name) <= len("cu.usbmodem"):
        raise ValueError(f"REFUSED incomplete usbmodem device {device!r}")
    if any(bad in lower for bad in ("disk", "nvme", "rdisk", "null", "zero", "mem", "kmem")):
        raise ValueError(f"REFUSED unsafe device name {device!r}")
    if os.path.islink(norm):
        resolved = os.path.realpath(norm)
        if not resolved.startswith("/dev/cu.usbmodem"):
            raise ValueError(f"REFUSED symlinked device {device!r} -> {resolved!r}")
    if os.path.exists(norm):
        st = os.stat(norm)
        if stat.S_ISBLK(st.st_mode):
            raise ValueError(f"REFUSED block device {device!r}")
    return norm


def crc32_bytes(data: bytes) -> int:
    """IEEE 802.3 CRC-32 matching AsiWinAgent.c crc32_buf()."""
    return zlib.crc32(data) & 0xFFFFFFFF


def compute_frame_crc(magic: int, cmd: int, seq: int, payload: bytes) -> int:
    """Compute IEEE 802.3 CRC-32 over header[0..16) + payload."""
    hdr_prefix = struct.pack("<4I", magic, cmd, seq, len(payload))
    return crc32_bytes(hdr_prefix + payload)


def pack_frame(cmd: int, seq: int, payload: bytes = b"") -> bytes:
    """Pack a validated VLNK frame into wire bytes."""
    if len(payload) > VLINK_MAX_PAYLOAD:
        raise VLinkProtocolError(f"payload length {len(payload)} exceeds VLINK_MAX_PAYLOAD ({VLINK_MAX_PAYLOAD})")
    crc = compute_frame_crc(VLINK_MAGIC, cmd, seq, payload)
    header = struct.pack(VLINK_HDR_FMT, VLINK_MAGIC, cmd, seq, len(payload), crc)
    return header + payload


def unpack_frame(raw: bytes) -> VLinkFrame:
    """Unpack and validate a single VLNK frame from a complete byte buffer."""
    if len(raw) < VLINK_HDR_SIZE:
        raise VLinkProtocolError(f"frame too short ({len(raw)} < {VLINK_HDR_SIZE})")
    magic, cmd, seq, payload_len, crc = struct.unpack_from(VLINK_HDR_FMT, raw, 0)
    if magic != VLINK_MAGIC:
        raise VLinkProtocolError(f"invalid VLNK magic 0x{magic:08x} (expected 0x{VLINK_MAGIC:08x})")
    if payload_len > VLINK_MAX_PAYLOAD:
        raise VLinkProtocolError(f"oversized VLNK payload_len {payload_len}")
    if len(raw) < VLINK_HDR_SIZE + payload_len:
        raise VLinkProtocolError(
            f"truncated VLNK frame: have {len(raw)} bytes, need {VLINK_HDR_SIZE + payload_len}"
        )
    payload = raw[VLINK_HDR_SIZE : VLINK_HDR_SIZE + payload_len]
    expected_crc = compute_frame_crc(magic, cmd, seq, payload)
    if crc != expected_crc:
        raise VLinkProtocolError(
            f"VLNK frame CRC-32 mismatch (got=0x{crc:08x}, expected=0x{expected_crc:08x})"
        )
    return VLinkFrame(magic=magic, cmd=cmd, seq=seq, payload=payload, crc32=crc)


def read_frame_from_stream(
    read_fn: Callable[[int], bytes],
    timeout_s: float = 15.0,
) -> VLinkFrame:
    """Read and synchronize one validated VLNK frame from a streaming byte reader."""
    deadline = time.monotonic() + timeout_s

    def read_exact(n: int, active: bool = False) -> bytes:
        buf = bytearray()
        empty_polls = 0
        while len(buf) < n:
            if time.monotonic() > deadline:
                raise TimeoutError(f"Timed out waiting for {n} bytes on VLink (received {len(buf)})")
            chunk = read_fn(n - len(buf))
            if chunk:
                buf.extend(chunk)
                empty_polls = 0
            else:
                empty_polls += 1
                if active and empty_polls <= 16:
                    time.sleep(0.0005)
                elif active and empty_polls <= 64:
                    time.sleep(0.002)
                else:
                    time.sleep(0.005)
        return bytes(buf)

    # Synchronize on 4-byte "VLNK" magic, skipping any leading noise
    matched = 0
    while matched < 4:
        b = read_exact(1, active=(matched > 0))
        if b[0] == VLINK_MAGIC_BYTES[matched]:
            matched += 1
        elif b[0] == VLINK_MAGIC_BYTES[0]:
            matched = 1
        else:
            matched = 0

    hdr_rest = read_exact(VLINK_HDR_SIZE - 4, active=True)
    magic, cmd, seq, payload_len, crc = struct.unpack(VLINK_HDR_FMT, VLINK_MAGIC_BYTES + hdr_rest)
    if payload_len > VLINK_MAX_PAYLOAD:
        raise VLinkProtocolError(f"oversized VLNK payload_len {payload_len}")
    payload = read_exact(payload_len, active=True) if payload_len > 0 else b""
    expected_crc = compute_frame_crc(magic, cmd, seq, payload)
    if crc != expected_crc:
        raise VLinkProtocolError(
            f"VLNK stream CRC-32 mismatch on cmd=0x{cmd:x} seq={seq} "
            f"(got=0x{crc:08x}, expected=0x{expected_crc:08x})"
        )
    return VLinkFrame(magic=magic, cmd=cmd, seq=seq, payload=payload, crc32=crc)


# ============================================================================
# Command Payload Encoders / Decoders
# ============================================================================


def encode_exec_request(command: str, timeout_ms: int = 60000) -> bytes:
    cmd_bytes = command.encode("utf-8")
    return struct.pack("<II", int(timeout_ms), len(cmd_bytes)) + cmd_bytes


def decode_exec_response(payload: bytes) -> dict[str, Any]:
    if len(payload) < 12:
        raise VLinkProtocolError(f"EXEC response too short ({len(payload)} < 12)")
    exit_code_u32, flags, out_len = struct.unpack_from("<III", payload, 0)
    if 12 + out_len > len(payload):
        raise VLinkProtocolError(f"EXEC response truncated (out_len={out_len}, payload={len(payload)})")
    exit_code = struct.unpack("<i", struct.pack("<I", exit_code_u32))[0]
    output_bytes = payload[12 : 12 + out_len]
    return {
        "exit_code": exit_code,
        "flags": flags,
        "timed_out": bool(flags & VLINK_EXEC_FLAG_TIMEOUT),
        "truncated": bool(flags & VLINK_EXEC_FLAG_TRUNCATED),
        "output_bytes": output_bytes,
        "output": output_bytes.decode("utf-8", errors="replace"),
    }


def encode_upload_request(remote_path: str, data: bytes, append: bool = False) -> bytes:
    path_bytes = remote_path.encode("utf-8")
    flags = VLINK_UPLOAD_FLAG_APPEND if append else 0
    data_crc = crc32_bytes(data)
    return struct.pack("<IIII", flags, data_crc, len(path_bytes), len(data)) + path_bytes + data


def decode_upload_response(payload: bytes) -> dict[str, Any]:
    if len(payload) < 12:
        raise VLinkProtocolError(f"UPLOAD response too short ({len(payload)} < 12)")
    written, verified_crc, win32_err = struct.unpack_from("<III", payload, 0)
    return {
        "bytes_written": written,
        "verified_crc32": verified_crc,
        "win32_error": win32_err,
    }


def encode_download_request(remote_path: str, offset: int = 0, max_bytes: int = VLINK_DEFAULT_CHUNK) -> bytes:
    path_bytes = remote_path.encode("utf-8")
    return struct.pack("<QII", int(offset), int(max_bytes), len(path_bytes)) + path_bytes


def decode_download_response(payload: bytes) -> dict[str, Any]:
    if len(payload) < 24:
        raise VLinkProtocolError(f"DOWNLOAD response too short ({len(payload)} < 24)")
    total_size, offset, data_len, data_crc = struct.unpack_from("<QQII", payload, 0)
    if 24 + data_len > len(payload):
        raise VLinkProtocolError(f"DOWNLOAD response truncated (data_len={data_len}, payload={len(payload)})")
    data = payload[24 : 24 + data_len]
    actual_crc = crc32_bytes(data)
    if actual_crc != data_crc:
        raise VLinkProtocolError(
            f"DOWNLOAD chunk CRC-32 mismatch @ offset={offset} "
            f"(got=0x{actual_crc:08x}, expected=0x{data_crc:08x})"
        )
    return {
        "total_size": total_size,
        "offset": offset,
        "data_len": data_len,
        "data_crc32": data_crc,
        "data": data,
    }


def encode_reboot_request(force: bool = False, poweroff: bool = False, delay_sec: int = 1) -> bytes:
    flags = 0
    if force:
        flags |= VLINK_REBOOT_FLAG_FORCE
    if poweroff:
        flags |= VLINK_REBOOT_FLAG_POWEROFF
    return struct.pack("<II", flags, int(delay_sec))


# ============================================================================
# Serial Transport & VLinkClient
# ============================================================================


class SerialVLinkTransport:
    """pyserial wrapper for /dev/cu.usbmodem* VLink CDC transport."""

    def __init__(self, device: str, baudrate: int = 115200, timeout: float = 0.25):
        self.device = assert_safe_tty(device)
        import serial

        self._ser = serial.Serial(self.device, baudrate=baudrate, timeout=timeout, write_timeout=10.0)
        try:
            self._ser.reset_input_buffer()
        except Exception:
            pass

    def read(self, n: int) -> bytes:
        return bytes(self._ser.read(n))

    def write(self, data: bytes) -> int:
        written = 0
        view = memoryview(data)
        while written < len(data):
            chunk = view[written : written + 16384]
            w = self._ser.write(chunk)
            written += w if w else len(chunk)
        self._ser.flush()
        return written

    def close(self) -> None:
        try:
            self._ser.close()
        except Exception:
            pass

    def __enter__(self) -> "SerialVLinkTransport":
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()


class VLinkClient:
    """High-level VLNK RPC client operating over any read/write byte transport."""

    def __init__(self, transport: Any, default_timeout_s: float = 30.0):
        self._transport = transport
        self._seq = 0
        self._default_timeout_s = default_timeout_s

    def _next_seq(self) -> int:
        self._seq = (self._seq + 1) & 0xFFFFFFFF
        if self._seq == 0:
            self._seq = 1
        return self._seq

    def request(self, cmd: int, payload: bytes = b"", timeout_s: float | None = None) -> VLinkFrame:
        seq = self._next_seq()
        frame_bytes = pack_frame(cmd, seq, payload)
        self._transport.write(frame_bytes)
        t_out = timeout_s if timeout_s is not None else self._default_timeout_s
        deadline = time.monotonic() + t_out
        while True:
            rem = max(0.1, deadline - time.monotonic())
            resp = read_frame_from_stream(self._transport.read, timeout_s=rem)
            if resp.seq != seq:
                if time.monotonic() >= deadline:
                    raise TimeoutError(f"Timed out waiting for reply seq={seq} (last seq={resp.seq})")
                continue
            if resp.is_error:
                msg = resp.payload.decode("utf-8", errors="replace")
                raise VLinkRemoteError(cmd, seq, msg)
            if not resp.is_response or resp.base_cmd != cmd:
                raise VLinkProtocolError(
                    f"Unexpected VLNK reply cmd=0x{resp.cmd:08x} for request cmd=0x{cmd:08x}"
                )
            return resp

    def ping(self, timeout_s: float = 5.0) -> dict[str, Any]:
        resp = self.request(VLINK_CMD_PING, b"", timeout_s=timeout_s)
        try:
            return json.loads(resp.payload.decode("utf-8"))
        except Exception as exc:
            raise VLinkProtocolError(f"Invalid PING JSON payload: {exc}") from exc

    def exec(self, command: str, timeout_ms: int = 60000) -> dict[str, Any]:
        req = encode_exec_request(command, timeout_ms=timeout_ms)
        resp = self.request(VLINK_CMD_EXEC, req, timeout_s=(timeout_ms / 1000.0) + 15.0)
        return decode_exec_response(resp.payload)

    def upload_bytes(
        self,
        remote_path: str,
        data: bytes,
        chunk_size: int = VLINK_DEFAULT_CHUNK,
        progress_cb: Callable[[int, int, float], None] | None = None,
    ) -> dict[str, Any]:
        if chunk_size <= 0 or chunk_size > VLINK_MAX_PAYLOAD - 1024:
            raise ValueError(f"Invalid chunk_size {chunk_size}")
        t0 = time.monotonic()
        total_crc = crc32_bytes(data)
        if len(data) == 0:
            req = encode_upload_request(remote_path, b"", append=False)
            resp = decode_upload_response(self.request(VLINK_CMD_UPLOAD, req).payload)
            elapsed_s = max(1e-6, time.monotonic() - t0)
            if progress_cb:
                progress_cb(0, 0, elapsed_s)
            return {
                "remote_path": remote_path,
                "bytes_written": resp["bytes_written"],
                "crc32": total_crc,
                "chunks": 1,
                "elapsed_s": round(elapsed_s, 3),
                "kib_per_sec": 0.0,
            }

        written_total = 0
        chunks = 0
        total_len = len(data)
        for off in range(0, total_len, chunk_size):
            part = data[off : off + chunk_size]
            part_crc = crc32_bytes(part)
            req = encode_upload_request(remote_path, part, append=(off > 0))
            chunk_timeout = max(30.0, (len(part) / (32.0 * 1024.0)) + 15.0)
            resp = decode_upload_response(self.request(VLINK_CMD_UPLOAD, req, timeout_s=chunk_timeout).payload)
            if resp["bytes_written"] != len(part) or resp["verified_crc32"] != part_crc:
                raise VLinkProtocolError(
                    f"UPLOAD verification mismatch @ offset={off}: "
                    f"written={resp['bytes_written']}/{len(part)}, "
                    f"crc=0x{resp['verified_crc32']:08x}/0x{part_crc:08x}"
                )
            written_total += resp["bytes_written"]
            chunks += 1
            if progress_cb:
                progress_cb(written_total, total_len, max(1e-6, time.monotonic() - t0))

        elapsed_s = max(1e-6, time.monotonic() - t0)
        return {
            "remote_path": remote_path,
            "bytes_written": written_total,
            "crc32": total_crc,
            "chunks": chunks,
            "elapsed_s": round(elapsed_s, 3),
            "kib_per_sec": round((written_total / 1024.0) / elapsed_s, 1),
        }

    def upload_file(
        self,
        local_path: Path,
        remote_path: str,
        chunk_size: int = VLINK_DEFAULT_CHUNK,
        progress_cb: Callable[[int, int, float], None] | None = None,
    ) -> dict[str, Any]:
        data = Path(local_path).read_bytes()
        return self.upload_bytes(remote_path, data, chunk_size=chunk_size, progress_cb=progress_cb)

    def download_bytes(
        self,
        remote_path: str,
        chunk_size: int = VLINK_DEFAULT_CHUNK,
        progress_cb: Callable[[int, int, float], None] | None = None,
    ) -> tuple[bytes, int]:
        out = bytearray()
        offset = 0
        t0 = time.monotonic()
        chunk_timeout = max(30.0, (chunk_size / (32.0 * 1024.0)) + 15.0)
        while True:
            req = encode_download_request(remote_path, offset=offset, max_bytes=chunk_size)
            resp = decode_download_response(self.request(VLINK_CMD_DOWNLOAD, req, timeout_s=chunk_timeout).payload)
            out.extend(resp["data"])
            offset += resp["data_len"]
            if progress_cb:
                progress_cb(offset, int(resp["total_size"]), max(1e-6, time.monotonic() - t0))
            if resp["data_len"] == 0 or offset >= resp["total_size"]:
                break
        data = bytes(out)
        return data, crc32_bytes(data)

    def download_file(
        self,
        remote_path: str,
        local_path: Path,
        chunk_size: int = VLINK_DEFAULT_CHUNK,
        progress_cb: Callable[[int, int, float], None] | None = None,
    ) -> dict[str, Any]:
        t0 = time.monotonic()
        data, crc = self.download_bytes(remote_path, chunk_size=chunk_size, progress_cb=progress_cb)
        dst = Path(local_path)
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        elapsed_s = max(1e-6, time.monotonic() - t0)
        return {
            "remote_path": remote_path,
            "local_path": str(dst),
            "bytes": len(data),
            "crc32": crc,
            "elapsed_s": round(elapsed_s, 3),
            "kib_per_sec": round((len(data) / 1024.0) / elapsed_s, 1) if data else 0.0,
        }

    def reboot(self, force: bool = False, poweroff: bool = False, delay_sec: int = 1) -> dict[str, Any]:
        req = encode_reboot_request(force=force, poweroff=poweroff, delay_sec=delay_sec)
        resp = self.request(VLINK_CMD_REBOOT, req, timeout_s=10.0)
        try:
            return json.loads(resp.payload.decode("utf-8"))
        except Exception:
            return {"rebooting": True}


# ============================================================================
# Subcommand Implementations
# ============================================================================


def _open_client(dev: str, timeout_s: float = 30.0) -> tuple[SerialVLinkTransport, VLinkClient]:
    transport = SerialVLinkTransport(dev)
    return transport, VLinkClient(transport, default_timeout_s=timeout_s)


def cmd_ping(args: argparse.Namespace) -> int:
    with SerialVLinkTransport(args.dev) as tr:
        ctl = VLinkClient(tr)
        info = ctl.ping(timeout_s=args.timeout)
    if args.json:
        print(json.dumps(info, indent=2))
    else:
        up_s = int(info.get("uptime_ms", 0)) / 1000.0
        print(
            f"[VLINK-PING] host={info.get('hostname')} | os={info.get('os_build')} | "
            f"uptime={up_s:.1f}s | safeboot={info.get('safeboot_name')} ({info.get('safeboot')}) | "
            f"agent={info.get('agent_version')}"
        )
    return 0


def cmd_exec(args: argparse.Namespace) -> int:
    cmd_str = " ".join(args.command) if isinstance(args.command, list) else str(args.command)
    with SerialVLinkTransport(args.dev) as tr:
        ctl = VLinkClient(tr)
        res = ctl.exec(cmd_str, timeout_ms=int(args.timeout * 1000))
    if args.json:
        out_doc = {k: v for k, v in res.items() if k != "output_bytes"}
        print(json.dumps(out_doc, indent=2))
    else:
        if res["output"]:
            sys.stdout.write(res["output"])
            if not res["output"].endswith("\n"):
                sys.stdout.write("\n")
            sys.stdout.flush()
        if res["timed_out"]:
            print(f"[VLINK-EXEC] TIMED OUT after {args.timeout}s", file=sys.stderr)
    return 0 if res["exit_code"] == 0 else (res["exit_code"] & 0xFF or 1)


def _make_progress_printer(label: str) -> Callable[[int, int, float], None]:
    def _cb(done: int, total: int, elapsed_s: float) -> None:
        pct = (100.0 * done / total) if total > 0 else 100.0
        kib_s = (done / 1024.0) / max(1e-6, elapsed_s)
        eta_s = ((total - done) / (kib_s * 1024.0)) if (total > done and kib_s > 0.1) else 0.0
        print(
            f"[{label}] {done}/{total} B ({pct:5.1f}%) | {kib_s:6.1f} KiB/s | eta {eta_s:.1f}s",
            file=sys.stderr,
            flush=True,
        )

    return _cb


def cmd_upload(args: argparse.Namespace) -> int:
    local_p = Path(args.local_path)
    if not local_p.is_file():
        print(f"[ERROR] Local file not found: {local_p}", file=sys.stderr)
        return 1
    cb = _make_progress_printer("VLINK-UPLOAD") if getattr(args, "progress", False) else None
    with SerialVLinkTransport(args.dev) as tr:
        ctl = VLinkClient(tr)
        res = ctl.upload_file(local_p, args.remote_path, chunk_size=args.chunk_size, progress_cb=cb)
    if args.json:
        print(json.dumps(res, indent=2))
    else:
        print(
            f"[VLINK-UPLOAD] {local_p} -> {res['remote_path']} "
            f"({res['bytes_written']} B, {res['chunks']} chunk(s), "
            f"{res['elapsed_s']:.2f}s @ {res['kib_per_sec']:.1f} KiB/s, crc32=0x{res['crc32']:08x})"
        )
    return 0


def cmd_download(args: argparse.Namespace) -> int:
    if os.path.normpath(str(args.local_path)).startswith("/dev"):
        raise ValueError(f"REFUSED unsafe local destination: {args.local_path}")
    cb = _make_progress_printer("VLINK-DOWNLOAD") if getattr(args, "progress", False) else None
    with SerialVLinkTransport(args.dev) as tr:
        ctl = VLinkClient(tr)
        res = ctl.download_file(
            args.remote_path, Path(args.local_path), chunk_size=args.chunk_size, progress_cb=cb
        )
    if args.json:
        print(json.dumps(res, indent=2))
    else:
        print(
            f"[VLINK-DOWNLOAD] {res['remote_path']} -> {res['local_path']} "
            f"({res['bytes']} B, {res['elapsed_s']:.2f}s @ {res['kib_per_sec']:.1f} KiB/s, crc32=0x{res['crc32']:08x})"
        )
    return 0


def cmd_diag(args: argparse.Namespace) -> int:
    diag_flag = "--gpu-wddm" if getattr(args, "gpu_wddm", False) else "--all"
    diag_cmd = f'"{args.diag_exe}" {diag_flag}'
    if args.full:
        diag_cmd += " & echo === PNPUTIL-PROBLEM === & pnputil /enum-devices /problem"
    with SerialVLinkTransport(args.dev) as tr:
        ctl = VLinkClient(tr)
        res = ctl.exec(diag_cmd, timeout_ms=int(args.timeout * 1000))
    if args.out:
        out_p = Path(args.out)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(res["output"], encoding="utf-8")
    if args.json:
        print(
            json.dumps(
                {
                    "exit_code": res["exit_code"],
                    "timed_out": res["timed_out"],
                    "output": res["output"],
                    "saved_to": args.out,
                },
                indent=2,
            )
        )
    else:
        sys.stdout.write(res["output"])
        if res["output"] and not res["output"].endswith("\n"):
            sys.stdout.write("\n")
    return 0 if res["exit_code"] == 0 else (res["exit_code"] & 0xFF or 1)


def resolve_driver_package_files(driver: str, pkg_dir: str | None, signed_root: Path) -> tuple[Path, list[Path]]:
    """Locate .sys/.inf/.cat files for a driver package."""
    root = Path(pkg_dir) if pkg_dir else (signed_root / driver)
    if not root.is_dir():
        raise FileNotFoundError(f"Signed driver package directory not found: {root}")
    files = sorted(
        p for p in root.iterdir()
        if p.is_file() and p.suffix.lower() in (".sys", ".inf", ".cat", ".dll", ".json")
    )
    if not any(p.suffix.lower() == ".inf" for p in files):
        raise FileNotFoundError(f"No .inf file found in driver package directory: {root}")
    return root, files


def cmd_swap_driver(args: argparse.Namespace) -> int:
    pkg_root, files = resolve_driver_package_files(args.driver, args.pkg_dir, Path(args.signed_root))
    inf_file = next(p for p in files if p.suffix.lower() == ".inf")
    remote_dir = f"{args.stage_dir.rstrip(chr(92))}\\{args.driver}"

    with SerialVLinkTransport(args.dev) as tr:
        ctl = VLinkClient(tr)
        uploaded = []
        for f in files:
            rpath = f"{remote_dir}\\{f.name}"
            res = ctl.upload_file(f, rpath)
            uploaded.append(res)
            if not args.json:
                print(f"[SWAP-DRIVER] Uploaded {f.name} -> {rpath} (crc32=0x{res['crc32']:08x})")

        remote_inf = f"{remote_dir}\\{inf_file.name}"
        install_cmd = f'pnputil /add-driver "{remote_inf}" /install'
        res_inst = ctl.exec(install_cmd, timeout_ms=90000)
        res_prob = ctl.exec("pnputil /enum-devices /problem", timeout_ms=30000)

        rebooted = False
        if args.reboot and res_inst["exit_code"] in (0, 3010):
            ctl.reboot(force=args.force, delay_sec=1)
            rebooted = True

    report = {
        "driver": args.driver,
        "package_dir": str(pkg_root),
        "remote_dir": remote_dir,
        "uploaded": uploaded,
        "install_exit_code": res_inst["exit_code"],
        "install_output": res_inst["output"],
        "problem_devices_output": res_prob["output"],
        "rebooted": rebooted,
    }
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(res_inst["output"])
        print(f"[SWAP-DRIVER] pnputil exit_code={res_inst['exit_code']} (rebooted={rebooted})")
    return 0 if res_inst["exit_code"] in (0, 3010) else 1


# ============================================================================
# WINESP Boot Payload Deployment (`push-boot`)
# ============================================================================

WINESP_TARGET_PRESETS: dict[str, str] = {
    "boot.bin": "m1n1\\boot.bin",
    "m1n1": "m1n1\\boot.bin",
    "boot.wim": "sources\\boot.wim",
    "winpe": "sources\\boot.wim",
}

_UNSAFE_WIN_PATH_CHARS = frozenset('"\'&|<>^;%!`$*?\r\n\0')


def normalize_winesp_target(target: str) -> str:
    """Resolve presets and validate a relative target path under WINESP."""
    raw = str(target).strip()
    if not raw:
        raise ValueError("WINESP target path must not be empty")
    preset = WINESP_TARGET_PRESETS.get(raw.lower())
    if preset is not None:
        return preset
    if any(ch in _UNSAFE_WIN_PATH_CHARS for ch in raw):
        raise ValueError(f"REFUSED unsafe characters in WINESP target path: {target!r}")
    if ":" in raw:
        raise ValueError(f"REFUSED drive-qualified WINESP target path (must be relative): {target!r}")
    norm = raw.replace("/", "\\").lstrip("\\")
    if not norm or norm.endswith("\\"):
        raise ValueError(f"Invalid WINESP target file path: {target!r}")
    parts = [p for p in norm.split("\\") if p]
    if not parts or any(p in (".", "..") for p in parts):
        raise ValueError(f"REFUSED path traversal in WINESP target path: {target!r}")
    return "\\".join(parts)


def normalize_drive_letter(drive: str) -> str:
    """Validate and normalize a temporary ESP mount drive letter (e.g. 'S' or 'S:' -> 'S:')."""
    raw = str(drive).strip().rstrip("\\")
    if len(raw) == 1 and raw.isalpha():
        raw = f"{raw}:"
    if len(raw) != 2 or not raw[0].isalpha() or raw[1] != ":":
        raise ValueError(f"Invalid Windows drive letter: {drive!r}")
    norm = f"{raw[0].upper()}:"
    if norm in ("C:", "X:"):
        raise ValueError(f"REFUSED unsafe ESP mount drive {norm!r} (OS / WinPE system drive)")
    return norm


def compute_file_sha256(path: Path) -> tuple[str, int]:
    """Stream a local file and return (lowercase_sha256_hex, size_bytes)."""
    h = hashlib.sha256()
    total = 0
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
            total += len(chunk)
    return h.hexdigest().lower(), total


def parse_remote_size(output: str) -> int | None:
    """Extract `SIZE=<bytes>` from cmd.exe output."""
    m = re.search(r"(?m)^SIZE=(\d+)\s*$", output)
    return int(m.group(1)) if m else None


def parse_certutil_sha256(output: str) -> str | None:
    """Extract the 64-hex-digit SHA-256 digest from `certutil -hashfile <path> SHA256` output."""
    for line in output.splitlines():
        compact = re.sub(r"\s+", "", line)
        if re.fullmatch(r"[0-9a-fA-F]{64}", compact):
            return compact.lower()
    return None


def parse_guest_staging_probe(output: str) -> tuple[bool, str]:
    """Parse guest environment probe output -> (is_winpe, chosen_staging_dir)."""
    is_winpe = bool(re.search(r"(?m)^IS_WINPE=1\s*$", output))
    writable: list[str] = []
    for m in re.finditer(r"(?m)^(?:WRITABLE|STAGE_DIR)=(.+?)\s*$", output):
        candidate = m.group(1).strip().rstrip("\\")
        if candidate and candidate.lower() not in {w.lower() for w in writable}:
            writable.append(candidate)
    if not writable:
        raise VLinkError(f"Could not detect a writable guest staging directory (probe output: {output.strip()!r})")

    preferred = ("x:\\temp", "c:\\asiwinstage") if is_winpe else ("c:\\asiwinstage", "x:\\temp")
    for pref in preferred:
        for cand in writable:
            if cand.lower() == pref:
                return is_winpe, cand
    return is_winpe, writable[0]


def detect_guest_staging(ctl: Any, timeout_ms: int = 30000) -> tuple[bool, str]:
    """Detect whether guest is WinPE and locate a writable staging directory over VLink."""
    probe_cmd = (
        '(if exist "X:\\Windows\\System32\\wpeutil.exe" (echo IS_WINPE=1) else (echo IS_WINPE=0)) & '
        '(mkdir "C:\\AsiWinStage" 2>nul & (echo ok>"C:\\AsiWinStage\\.asiwin_probe" 2>nul && '
        'del /f /q "C:\\AsiWinStage\\.asiwin_probe" 2>nul && echo WRITABLE=C:\\AsiWinStage)) & '
        '(mkdir "X:\\Temp" 2>nul & (echo ok>"X:\\Temp\\.asiwin_probe" 2>nul && '
        'del /f /q "X:\\Temp\\.asiwin_probe" 2>nul && echo WRITABLE=X:\\Temp)) & '
        '(if defined TEMP (mkdir "%TEMP%" 2>nul & (echo ok>"%TEMP%\\.asiwin_probe" 2>nul && '
        'del /f /q "%TEMP%\\.asiwin_probe" 2>nul && echo WRITABLE=%TEMP%))) & ver >nul'
    )
    res = ctl.exec(probe_cmd, timeout_ms=timeout_ms)
    return parse_guest_staging_probe(res["output"])


def parse_diskpart_volumes(output: str) -> list[dict[str, Any]]:
    """Parse `diskpart` `list volume` output into structured volume records."""
    lines = output.splitlines()
    col_spans: list[tuple[int, int]] | None = None
    for line in lines:
        if re.match(r"^\s*-{4,}\s+-{2,}\s+-{4,}", line):
            col_spans = [m.span() for m in re.finditer(r"-+", line)]
            break

    volumes: list[dict[str, Any]] = []
    known_fs = {"FAT32", "FAT16", "FAT", "NTFS", "EXFAT", "REFS", "RAW", "UDF"}

    for line in lines:
        m_vol = re.match(r"^\s*Volume\s+(\d+)\b", line, re.IGNORECASE)
        if not m_vol:
            continue
        vol_num = int(m_vol.group(1))
        parsed_via_cols = False
        if col_spans and len(col_spans) >= 5:
            def _slice(idx: int, to_end: bool = False) -> str:
                s, e = col_spans[idx]
                if s >= len(line):
                    return ""
                return line[s:].strip() if to_end else line[s:e].strip()

            fs_col = _slice(3).upper()
            if fs_col in known_fs:
                ltr = _slice(1).upper()
                if len(ltr) != 1 or not ltr.isalpha():
                    ltr = ""
                info = _slice(7, to_end=True) if len(col_spans) >= 8 else _slice(4, to_end=True)
                volumes.append(
                    {
                        "volume": vol_num,
                        "letter": ltr,
                        "label": _slice(2),
                        "fs": fs_col,
                        "info": info,
                    }
                )
                parsed_via_cols = True

        if not parsed_via_cols:
            m_re = re.match(
                r"^\s*Volume\s+(\d+)\s+(.*?)\b(FAT32|FAT16|FAT|NTFS|EXFAT|REFS|RAW|UDF)\b(.*)$",
                line,
                re.IGNORECASE,
            )
            if not m_re:
                continue
            pre = m_re.group(2).strip()
            fs = m_re.group(3).upper()
            tail = m_re.group(4).strip()
            ltr = ""
            label = ""
            m_ltr = re.match(r"^([A-Za-z])(?:\s+(.*))?$", pre)
            if m_ltr:
                ltr = m_ltr.group(1).upper()
                label = (m_ltr.group(2) or "").strip()
            else:
                label = pre
            volumes.append(
                {
                    "volume": vol_num,
                    "letter": ltr,
                    "label": label,
                    "fs": fs,
                    "info": tail,
                }
            )
    return volumes


def select_winesp_volume(volumes: list[dict[str, Any]]) -> dict[str, Any] | None:
    """Pick the WINESP (or fallback FAT/FAT32 EFI System Partition) from parsed diskpart volumes."""
    for v in volumes:
        if v.get("label", "").strip().upper() == "WINESP":
            return v
    for v in volumes:
        if v.get("fs", "").upper() in ("FAT32", "FAT", "FAT16") and "system" in v.get("info", "").lower():
            return v
    for v in volumes:
        if v.get("fs", "").upper() in ("FAT32", "FAT", "FAT16") and "hidden" in v.get("info", "").lower():
            return v
    return None


def _vol_output_is_winesp(output: str) -> bool:
    return bool(re.search(r"\bWINESP\b", output, re.IGNORECASE))


def mount_winesp(
    ctl: Any,
    drive: str,
    *,
    is_winpe: bool,
    stage_dir: str,
    timeout_ms: int = 60000,
) -> dict[str, Any]:
    """Mount WINESP / EFI System Partition onto `drive` (default S:).

    Strategy:
      1. If `drive` is already mounted and looks like WINESP/ESP, reuse it without unmounting later.
      2. Try `mountvol S: /S` first; accept immediately if its volume label is `WINESP`.
      3. If `mountvol` fails or mounted a non-WINESP ESP, unmount it and query PowerShell
         `Get-Volume`/`Get-Partition` for `WINESP` (or GPT EFI System Partition) and assign `S:`.
      4. If PowerShell is unavailable or fails (e.g. WinPE), query `diskpart` `list volume`
         for `WINESP` / FAT32 `System` volume and assign `S:`.
      5. As a final fallback if `mountvol S: /S` succeeded earlier on an unlabeled ESP and no
         separate WINESP volume was found, re-mount via `mountvol S: /S`.
    """
    drv = normalize_drive_letter(drive)
    letter = drv[0]

    # 1. Check whether requested drive is already mounted
    chk = ctl.exec(
        f'if exist "{drv}\\" (echo ALREADY_MOUNTED=1 & vol {drv} & '
        f'(if exist "{drv}\\m1n1" echo HAS_M1N1=1) & (if exist "{drv}\\EFI" echo HAS_EFI=1)) '
        f'else (echo ALREADY_MOUNTED=0)',
        timeout_ms=min(timeout_ms, 30000),
    )
    chk_out = chk["output"]
    if re.search(r"(?m)^ALREADY_MOUNTED=1\s*$", chk_out):
        if (
            _vol_output_is_winesp(chk_out)
            or re.search(r"(?m)^HAS_M1N1=1\s*$", chk_out)
            or re.search(r"(?m)^HAS_EFI=1\s*$", chk_out)
        ):
            return {
                "drive": drv,
                "mounted_by_us": False,
                "mount_method": "existing",
                "volume_num": None,
            }
        raise VLinkError(
            f"Drive {drv} is already mounted and does not appear to be WINESP/ESP; specify an unused --drive"
        )

    # 2. Try `mountvol <drive> /S` first
    mountvol_fallback_ok = False
    mv = ctl.exec(
        f'mountvol {drv} /S && (echo MOUNTVOL_OK=1 & vol {drv} & '
        f'(if exist "{drv}\\m1n1" echo HAS_M1N1=1) & (if exist "{drv}\\EFI" echo HAS_EFI=1))',
        timeout_ms=min(timeout_ms, 30000),
    )
    if mv["exit_code"] == 0 and re.search(r"(?m)^MOUNTVOL_OK=1\s*$", mv["output"]):
        if _vol_output_is_winesp(mv["output"]):
            return {
                "drive": drv,
                "mounted_by_us": True,
                "mount_method": "mountvol",
                "volume_num": None,
            }
        # Mounted volume wasn't labeled WINESP: release S: temporarily while searching for WINESP
        mountvol_fallback_ok = True
        ctl.exec(f"mountvol {drv} /D", timeout_ms=min(timeout_ms, 30000))

    # 3. Query PowerShell Get-Volume / Get-Partition for WINESP or GPT EFI System Partition
    ps_script = (
        "$v = Get-Volume | Where-Object { $_.FileSystemLabel -eq 'WINESP' } | Select-Object -First 1; "
        "$p = $null; "
        "if ($v) { "
        "  if ($v.DriveLetter) { Write-Output ('PS_EXISTING_DRIVE=' + $v.DriveLetter + ':'); exit 0 } "
        "  $p = Get-Partition | Where-Object { (Get-Volume -Partition $_ -ErrorAction SilentlyContinue).UniqueId -eq $v.UniqueId } | Select-Object -First 1 "
        "} "
        "if (-not $p) { "
        "  $p = Get-Partition | Where-Object { $_.GptType -eq '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}' } | Select-Object -First 1 "
        "} "
        "if (-not $p) { Write-Output 'PS_NOT_FOUND=1'; exit 2 } "
        "if ($p.DriveLetter) { Write-Output ('PS_EXISTING_DRIVE=' + $p.DriveLetter + ':'); exit 0 } "
        f"Set-Partition -DiskNumber $p.DiskNumber -PartitionNumber $p.PartitionNumber -NewDriveLetter {letter}; "
        f"Write-Output 'PS_MOUNTED={drv}'"
    )
    ps_res = ctl.exec(
        f'powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "{ps_script}"',
        timeout_ms=min(timeout_ms, 45000),
    )
    if ps_res["exit_code"] == 0:
        m_ex = re.search(r"(?m)^PS_EXISTING_DRIVE=([A-Za-z]:)\s*$", ps_res["output"])
        if m_ex:
            return {
                "drive": m_ex.group(1).upper(),
                "mounted_by_us": False,
                "mount_method": "powershell-existing",
                "volume_num": None,
            }
        if re.search(rf"(?m)^PS_MOUNTED={re.escape(drv)}\s*$", ps_res["output"]):
            return {
                "drive": drv,
                "mounted_by_us": True,
                "mount_method": "powershell",
                "volume_num": None,
            }

    # 4. Fallback to `diskpart` (works in both full Windows and minimal WinPE without PowerShell)
    dp_list_script = f"{stage_dir}\\asiwin_listvol.dp"
    dp_list = ctl.exec(
        f'(echo list volume& echo exit) > "{dp_list_script}" & '
        f'diskpart /s "{dp_list_script}" & del /f /q "{dp_list_script}" 2>nul',
        timeout_ms=min(timeout_ms, 45000),
    )
    vols = parse_diskpart_volumes(dp_list["output"])
    chosen = select_winesp_volume(vols)
    if chosen is not None:
        if chosen["letter"]:
            return {
                "drive": f"{chosen['letter']}:",
                "mounted_by_us": False,
                "mount_method": "diskpart-existing",
                "volume_num": chosen["volume"],
            }
        dp_assign_script = f"{stage_dir}\\asiwin_mount_esp.dp"
        dp_assign = ctl.exec(
            f'(echo select volume {chosen["volume"]}& echo assign letter={letter}& echo exit) '
            f'> "{dp_assign_script}" & diskpart /s "{dp_assign_script}" & '
            f'del /f /q "{dp_assign_script}" 2>nul',
            timeout_ms=min(timeout_ms, 45000),
        )
        if dp_assign["exit_code"] == 0:
            return {
                "drive": drv,
                "mounted_by_us": True,
                "mount_method": "diskpart",
                "volume_num": chosen["volume"],
            }

    # 5. Last resort: if mountvol /S worked earlier on an unlabeled ESP, re-mount it
    if mountvol_fallback_ok:
        mv2 = ctl.exec(f"mountvol {drv} /S", timeout_ms=min(timeout_ms, 30000))
        if mv2["exit_code"] == 0:
            return {
                "drive": drv,
                "mounted_by_us": True,
                "mount_method": "mountvol",
                "volume_num": None,
            }

    raise VLinkError(
        f"Failed to mount WINESP / EFI System Partition to {drv} "
        f"(mountvol rc={mv['exit_code']}, powershell rc={ps_res['exit_code']}, diskpart rc={dp_list['exit_code']})"
    )


def unmount_winesp(
    ctl: Any,
    mount_info: dict[str, Any],
    *,
    is_winpe: bool,
    stage_dir: str,
    timeout_ms: int = 30000,
) -> bool:
    """Flush volume cache and unmount `mount_info['drive']` if we mounted it."""
    drv = mount_info["drive"]
    letter = drv[0]

    # Best-effort volume cache flush before unmount
    if not is_winpe:
        try:
            ctl.exec(
                f'powershell -NoProfile -NonInteractive -Command "Write-VolumeCache -DriveLetter {letter}"',
                timeout_ms=min(timeout_ms, 20000),
            )
        except Exception:
            pass

    if not mount_info.get("mounted_by_us"):
        return False

    res = ctl.exec(f"mountvol {drv} /D", timeout_ms=timeout_ms)
    if res["exit_code"] == 0:
        return True

    vol_num = mount_info.get("volume_num")
    if vol_num is not None:
        dp_rm = f"{stage_dir}\\asiwin_unmount_esp.dp"
        res2 = ctl.exec(
            f'(echo select volume {vol_num}& echo remove letter={letter}& echo exit) '
            f'> "{dp_rm}" & diskpart /s "{dp_rm}" & del /f /q "{dp_rm}" 2>nul',
            timeout_ms=timeout_ms,
        )
        if res2["exit_code"] == 0:
            return True

    if mount_info.get("mount_method") == "powershell":
        res3 = ctl.exec(
            f'powershell -NoProfile -NonInteractive -Command '
            f'"Get-Partition -DriveLetter {letter} | Remove-PartitionAccessPath -AccessPath \'{drv}\\\'"',
            timeout_ms=timeout_ms,
        )
        if res3["exit_code"] == 0:
            return True

    return False


def verify_remote_file_sha256(
    ctl: Any,
    remote_path: str,
    expected_sha256: str,
    expected_size: int,
    timeout_ms: int = 120000,
) -> tuple[int, str]:
    """Verify exact byte size and `certutil -hashfile` SHA-256 on the guest."""
    cmd = f'(for %F in ("{remote_path}") do @echo SIZE=%~zF) & certutil -hashfile "{remote_path}" SHA256'
    res = ctl.exec(cmd, timeout_ms=timeout_ms)
    if res["exit_code"] != 0:
        raise VLinkError(
            f"Remote hash verification command failed on {remote_path} "
            f"(rc={res['exit_code']}): {res['output'].strip()}"
        )
    got_size = parse_remote_size(res["output"])
    got_sha = parse_certutil_sha256(res["output"])
    if got_size != expected_size:
        raise VLinkError(
            f"Size mismatch on {remote_path}: got {got_size} bytes, expected {expected_size} bytes"
        )
    if got_sha != expected_sha256.lower():
        raise VLinkError(
            f"SHA-256 mismatch on {remote_path}: got {got_sha}, expected {expected_sha256.lower()}"
        )
    return got_size, got_sha


def push_boot(
    ctl: Any,
    local_file: str | Path,
    *,
    target: str = "m1n1\\boot.bin",
    drive: str = "S:",
    reboot: bool = False,
    timeout_s: float = 180.0,
    chunk_size: int = VLINK_DEFAULT_CHUNK,
    progress_cb: Callable[[int, int, float], None] | None = None,
) -> dict[str, Any]:
    """Upload, SHA-256 verify, and atomically swap a boot payload onto WINESP over VLink."""
    local_path = Path(local_file)
    if not local_path.is_file():
        raise FileNotFoundError(f"Local boot payload not found: {local_path}")
    rel_target = normalize_winesp_target(target)
    req_drive = normalize_drive_letter(drive)

    # 1. Compute local SHA-256 + exact byte size before touching guest
    local_sha256, local_size = compute_file_sha256(local_path)
    if local_size <= 0:
        raise ValueError(f"REFUSED empty 0-byte boot payload: {local_path}")

    exec_timeout_ms = max(15000, int(float(timeout_s) * 1000))

    # 2. Detect writable guest staging dir (C:\AsiWinStage on Windows, X:\Temp in WinPE) and upload
    is_winpe, stage_dir = detect_guest_staging(ctl, timeout_ms=min(exec_timeout_ms, 30000))
    safe_base = re.sub(r"[^A-Za-z0-9._-]", "_", local_path.name) or "payload.bin"
    stage_path = f"{stage_dir}\\{safe_base}.tmp"
    upload_res = ctl.upload_file(local_path, stage_path, chunk_size=chunk_size, progress_cb=progress_cb)

    # 3. Mount WINESP / EFI System Partition
    mount_info = mount_winesp(
        ctl,
        req_drive,
        is_winpe=is_winpe,
        stage_dir=stage_dir,
        timeout_ms=min(exec_timeout_ms, 60000),
    )

    active_drive = mount_info["drive"]
    final_path = f"{active_drive}\\{rel_target}"
    parent_dir = final_path.rsplit("\\", 1)[0]
    new_path = f"{final_path}.new"
    bak_path = f"{final_path}.bak"

    had_existing = False
    verified_new_sha = ""
    verified_final_sha = ""
    unmounted = False
    rebooted = False
    reboot_cmd: str | None = None

    try:
        # 4a. Create parent directory if needed and copy staged file to S:\<target>.new
        if parent_dir.upper() != active_drive.upper():
            copy_cmd = f'if not exist "{parent_dir}" mkdir "{parent_dir}" & copy /b /y "{stage_path}" "{new_path}"'
        else:
            copy_cmd = f'copy /b /y "{stage_path}" "{new_path}"'
        res_cp = ctl.exec(copy_cmd, timeout_ms=exec_timeout_ms)
        if res_cp["exit_code"] != 0:
            raise VLinkError(
                f"Failed copying staged payload to {new_path} (rc={res_cp['exit_code']}): {res_cp['output'].strip()}"
            )

        # 4b. Verify exact size + certutil SHA-256 on .new BEFORE touching existing target
        try:
            _, verified_new_sha = verify_remote_file_sha256(
                ctl, new_path, local_sha256, local_size, timeout_ms=exec_timeout_ms
            )
        except Exception:
            try:
                ctl.exec(f'del /f /q "{new_path}" 2>nul', timeout_ms=15000)
            except Exception:
                pass
            raise

        # 4c. Keep .bak backup of existing target if present (non-destructive copy first)
        res_bak = ctl.exec(
            f'if exist "{final_path}" (copy /b /y "{final_path}" "{bak_path}" && echo BACKUP_CREATED=1) '
            f'else (echo BACKUP_CREATED=0)',
            timeout_ms=exec_timeout_ms,
        )
        if res_bak["exit_code"] != 0:
            try:
                ctl.exec(f'del /f /q "{new_path}" 2>nul', timeout_ms=15000)
            except Exception:
                pass
            raise VLinkError(
                f"Failed creating backup {bak_path} (rc={res_bak['exit_code']}): {res_bak['output'].strip()}"
            )
        had_existing = bool(re.search(r"(?m)^BACKUP_CREATED=1\s*$", res_bak["output"]))

        # 4d. Atomically replace S:\<target> with verified S:\<target>.new
        res_mv = ctl.exec(f'move /y "{new_path}" "{final_path}"', timeout_ms=exec_timeout_ms)
        if res_mv["exit_code"] != 0:
            if had_existing:
                try:
                    ctl.exec(f'copy /b /y "{bak_path}" "{final_path}"', timeout_ms=exec_timeout_ms)
                except Exception:
                    pass
            try:
                ctl.exec(f'del /f /q "{new_path}" 2>nul', timeout_ms=15000)
            except Exception:
                pass
            raise VLinkError(
                f"Atomic move {new_path} -> {final_path} failed "
                f"(rc={res_mv['exit_code']}): {res_mv['output'].strip()}"
            )

        # 4e. Re-verify exact size + SHA-256 on final path; rollback from .bak if verification fails
        try:
            _, verified_final_sha = verify_remote_file_sha256(
                ctl, final_path, local_sha256, local_size, timeout_ms=exec_timeout_ms
            )
        except Exception:
            if had_existing:
                try:
                    ctl.exec(f'copy /b /y "{bak_path}" "{final_path}"', timeout_ms=exec_timeout_ms)
                except Exception:
                    pass
            else:
                try:
                    ctl.exec(f'del /f /q "{final_path}" 2>nul', timeout_ms=15000)
                except Exception:
                    pass
            raise
    finally:
        # Clean up guest staging temp file (best-effort)
        try:
            ctl.exec(f'del /f /q "{stage_path}" 2>nul', timeout_ms=15000)
        except Exception:
            pass
        # Flush and unmount S: if we mounted it
        try:
            unmounted = unmount_winesp(
                ctl,
                mount_info,
                is_winpe=is_winpe,
                stage_dir=stage_dir,
                timeout_ms=min(exec_timeout_ms, 30000),
            )
        except Exception:
            pass

    # 5. Optional clean reboot ONLY after verified atomic swap + unmount
    if reboot:
        reboot_cmd = "wpeutil reboot" if is_winpe else "shutdown /r /t 2"
        try:
            rb_res = ctl.exec(reboot_cmd, timeout_ms=15000)
            if rb_res["exit_code"] != 0:
                raise VLinkError(
                    f"Reboot command `{reboot_cmd}` failed (rc={rb_res['exit_code']}): {rb_res['output'].strip()}"
                )
            rebooted = True
        except (TimeoutError, OSError):
            if is_winpe:
                # wpeutil reboot can immediately reset the USB-C link before replying
                rebooted = True
            else:
                raise

    return {
        "ok": True,
        "local_file": str(local_path),
        "size_bytes": local_size,
        "sha256": local_sha256,
        "target": rel_target,
        "drive": active_drive,
        "final_path": final_path,
        "backup_path": bak_path if had_existing else None,
        "staging_path": stage_path,
        "is_winpe": is_winpe,
        "mounted_by_us": bool(mount_info["mounted_by_us"]),
        "mount_method": mount_info["mount_method"],
        "unmounted": unmounted,
        "upload": upload_res,
        "verified_new_sha256": verified_new_sha,
        "verified_final_sha256": verified_final_sha,
        "rebooted": rebooted,
        "reboot_cmd": reboot_cmd,
    }


def cmd_push_boot(args: argparse.Namespace) -> int:
    cb = _make_progress_printer("PUSH-BOOT") if getattr(args, "progress", False) else None
    try:
        with SerialVLinkTransport(args.dev) as tr:
            ctl = VLinkClient(tr)
            report = push_boot(
                ctl,
                args.local_file,
                target=args.target,
                drive=args.drive,
                reboot=args.reboot,
                timeout_s=args.timeout,
                chunk_size=args.chunk_size,
                progress_cb=cb,
            )
    except (FileNotFoundError, ValueError, VLinkError) as exc:
        if args.json:
            print(json.dumps({"ok": False, "error": str(exc)}, indent=2))
        else:
            print(f"[PUSH-BOOT] ERROR: {exc}", file=sys.stderr)
        return 1

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(
            f"[PUSH-BOOT] OK {report['local_file']} -> {report['final_path']} "
            f"({report['size_bytes']} B, sha256={report['sha256']}, "
            f"winpe={report['is_winpe']}, mount={report['mount_method']}, "
            f"unmounted={report['unmounted']}, rebooted={report['rebooted']})"
        )
    return 0


def build_test_vhdx_commands(
    parent_vhdx: str,
    diff_vhdx: str,
    bcd_guid: str | None = None,
    stage_driver_dir: str | None = None,
) -> list[str]:
    """Build Windows-side commands to create a 1-shot Differencing VHDX and arm bootsequence."""
    cmds: list[str] = []
    # Create differencing VHDX via diskpart script
    cmds.append(
        f'del /f /q "{diff_vhdx}" 2>nul & '
        f'(echo create vdisk file="{diff_vhdx}" parent="{parent_vhdx}"& '
        f'echo select vdisk file="{diff_vhdx}"& '
        f'echo attach vdisk& '
        f'echo exit) > "%TEMP%\\asiwin_mkdiff.dp" & '
        f'diskpart /s "%TEMP%\\asiwin_mkdiff.dp"'
    )
    if stage_driver_dir:
        cmds.append(
            f'dism /Image:V:\\ /Add-Driver /Driver:"{stage_driver_dir}" /Recurse /ForceUnsigned'
        )
    cmds.append(
        f'(echo select vdisk file="{diff_vhdx}"& echo detach vdisk& echo exit) > "%TEMP%\\asiwin_detach.dp" & '
        f'diskpart /s "%TEMP%\\asiwin_detach.dp"'
    )
    if bcd_guid:
        cmds.append(f'bcdedit /bootsequence {bcd_guid}')
    else:
        cmds.append(f'C:\\AsiWin\\setup_4entry_bcd.cmd /vhdx "{diff_vhdx}" /oneshot')
    return cmds


def cmd_test_vhdx(args: argparse.Namespace) -> int:
    stage_dir = None
    with SerialVLinkTransport(args.dev) as tr:
        ctl = VLinkClient(tr)
        if args.driver:
            _, files = resolve_driver_package_files(args.driver, args.pkg_dir, Path(args.signed_root))
            stage_dir = f"C:\\AsiWinStage\\{args.driver}"
            for f in files:
                ctl.upload_file(f, f"{stage_dir}\\{f.name}")

        cmds = build_test_vhdx_commands(
            parent_vhdx=args.parent,
            diff_vhdx=args.diff,
            bcd_guid=args.bcd_guid,
            stage_driver_dir=stage_dir,
        )
        results = []
        for c in cmds:
            r = ctl.exec(c, timeout_ms=120000)
            results.append({"cmd": c, "exit_code": r["exit_code"], "output": r["output"]})
            if not args.json:
                print(f"[TEST-VHDX] rc={r['exit_code']} :: {c}")
                if r["output"].strip():
                    print(r["output"].strip())
            if r["exit_code"] != 0:
                if args.json:
                    print(json.dumps({"ok": False, "steps": results}, indent=2))
                return 1

        if args.reboot:
            ctl.reboot(force=True, delay_sec=1)

    if args.json:
        print(json.dumps({"ok": True, "steps": results, "rebooted": bool(args.reboot)}, indent=2))
    return 0


def cmd_rollback(args: argparse.Namespace) -> int:
    cmds: list[str] = []
    if args.clear_bootsequence:
        cmds.append("bcdedit /deletevalue {bootmgr} bootsequence")
    if args.driver_inf:
        cmds.append(f'pnputil /delete-driver "{args.driver_inf}" /uninstall /force')
    if not cmds:
        cmds.append("bcdedit /deletevalue {bootmgr} bootsequence")

    with SerialVLinkTransport(args.dev) as tr:
        ctl = VLinkClient(tr)
        results = []
        for c in cmds:
            r = ctl.exec(c, timeout_ms=60000)
            results.append({"cmd": c, "exit_code": r["exit_code"], "output": r["output"]})
            if not args.json:
                print(f"[ROLLBACK] rc={r['exit_code']} :: {c}")
                if r["output"].strip():
                    print(r["output"].strip())
        if args.reboot:
            ctl.reboot(force=True, delay_sec=1)

    if args.json:
        print(json.dumps({"ok": True, "steps": results, "rebooted": bool(args.reboot)}, indent=2))
    return 0


def cmd_sac(args: argparse.Namespace) -> int:
    """Interact with Windows EMS/SAC serial console over USB-C CDC port."""
    dev = assert_safe_tty(args.sac_dev)
    import serial

    with serial.Serial(dev, baudrate=args.baud, timeout=0.2) as ser:
        if args.cmd:
            payload = (args.cmd + "\r\n").encode("ascii", errors="replace")
            ser.write(payload)
            ser.flush()
            deadline = time.monotonic() + float(args.timeout)
            collected = bytearray()
            while time.monotonic() < deadline:
                chunk = ser.read(4096)
                if chunk:
                    collected.extend(chunk)
                    sys.stdout.write(chunk.decode("utf-8", errors="replace"))
                    sys.stdout.flush()
                elif collected:
                    time.sleep(0.1)
                    more = ser.read(4096)
                    if more:
                        collected.extend(more)
                        sys.stdout.write(more.decode("utf-8", errors="replace"))
                        sys.stdout.flush()
                    else:
                        break
            return 0

        print(f"[SAC] Connected to {dev} @ {args.baud} baud. Press Ctrl+] to exit.", file=sys.stderr)
        stop = threading.Event()

        def reader() -> None:
            while not stop.is_set():
                data = ser.read(1024)
                if data:
                    sys.stdout.write(data.decode("utf-8", errors="replace"))
                    sys.stdout.flush()

        t = threading.Thread(target=reader, daemon=True)
        t.start()
        try:
            for line in sys.stdin:
                if line.startswith("\x1d"):
                    break
                ser.write(line.replace("\n", "\r\n").encode("utf-8"))
                ser.flush()
        except KeyboardInterrupt:
            pass
        finally:
            stop.set()
            t.join(timeout=1.0)
    return 0


def parse_listen_addr(listen: str) -> tuple[str, int]:
    if ":" not in listen:
        return "127.0.0.1", int(listen)
    host, port_s = listen.rsplit(":", 1)
    return (host or "127.0.0.1"), int(port_s)


def cmd_kd_bridge(args: argparse.Namespace) -> int:
    """Bridge USB-C KD serial CDC port <-> local TCP server for WinDbg / KD attachment."""
    dev = assert_safe_tty(args.kd_dev)
    host, port = parse_listen_addr(args.listen)
    import serial

    ser = serial.Serial(dev, baudrate=args.baud, timeout=0.05)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((host, port))
    srv.listen(1)
    print(f"[KD-BRIDGE] Bridging {dev} ({args.baud} baud) <-> tcp://{host}:{port} (Ctrl+C to stop)")

    try:
        while True:
            conn, addr = srv.accept()
            print(f"[KD-BRIDGE] Debugger connected from {addr[0]}:{addr[1]}")
            conn.setblocking(False)
            try:
                while True:
                    rlist, _, _ = select.select([conn], [], [], 0.02)
                    if rlist:
                        data = conn.recv(4096)
                        if not data:
                            break
                        ser.write(data)
                        ser.flush()
                    sdata = ser.read(4096)
                    if sdata:
                        conn.sendall(sdata)
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            finally:
                conn.close()
                print(f"[KD-BRIDGE] Debugger disconnected ({addr[0]}:{addr[1]})")
    except KeyboardInterrupt:
        print("\n[KD-BRIDGE] Shutting down.")
    finally:
        srv.close()
        ser.close()
    return 0


# ============================================================================
# CLI Parser & Entrypoint
# ============================================================================


def build_parser() -> argparse.ArgumentParser:
    default_vlink_dev = discover_usbmodem_dev("ASIWIN_VLINK_DEV", "3", DEFAULT_VLINK_DEV)
    default_sac_dev = discover_usbmodem_dev("ASIWIN_SAC_DEV", "2", DEFAULT_SAC_DEV)
    default_kd_dev = discover_usbmodem_dev("ASIWIN_KD_DEV", "2", DEFAULT_KD_DEV)

    ap = argparse.ArgumentParser(
        description="AsiWin Host <-> Windows 11 ARM64 VLink Bridge CLI ('VLNK' framed protocol)."
    )
    ap.add_argument(
        "--dev",
        default=default_vlink_dev,
        help=f"VLink USB-C CDC TTY device (default: {default_vlink_dev})",
    )
    ap.add_argument("--json", action="store_true", help="Emit JSON output where supported")
    sub = ap.add_subparsers(dest="subcmd", required=True)

    p_ping = sub.add_parser("ping", help="Ping live AsiWinAgent over VLink")
    p_ping.add_argument("--timeout", type=float, default=5.0)

    p_exec = sub.add_parser("exec", help="Execute command inside live Windows via cmd.exe /c")
    p_exec.add_argument("command", nargs="+", help="Command string to run")
    p_exec.add_argument("--timeout", type=float, default=60.0, help="Command timeout in seconds")

    p_up = sub.add_parser("upload", help="Upload local file to live Windows with CRC-32 verification")
    p_up.add_argument("local_path", help="Local source file")
    p_up.add_argument("remote_path", help="Remote Windows destination path (e.g. C:\\AsiWinStage\\foo.sys)")
    p_up.add_argument("--chunk-size", type=int, default=VLINK_DEFAULT_CHUNK)
    p_up.add_argument("--progress", action="store_true", help="Print per-chunk throughput & ETA to stderr")

    p_dl = sub.add_parser("download", help="Download remote Windows file with CRC-32 verification")
    p_dl.add_argument("remote_path", help="Remote Windows file path")
    p_dl.add_argument("local_path", help="Local destination path")
    p_dl.add_argument("--chunk-size", type=int, default=VLINK_DEFAULT_CHUNK)
    p_dl.add_argument("--progress", action="store_true", help="Print per-chunk throughput & ETA to stderr")

    p_diag = sub.add_parser("diag", help="Run asiwin_diag.exe --all (or --gpu-wddm) inside live Windows")
    p_diag.add_argument("--diag-exe", default="C:\\AsiWin\\asiwin_diag.exe")
    p_diag.add_argument("--gpu-wddm", action="store_true", help="Run focused WDDM 3D GPU / DXGI / Vulkan / Media / ANE / Sleep check")
    p_diag.add_argument("--full", action="store_true", help="Also run pnputil /enum-devices /problem")
    p_diag.add_argument("--out", default=None, help="Optional local path to save diagnostic output")
    p_diag.add_argument("--timeout", type=float, default=90.0)

    p_swap = sub.add_parser("swap-driver", help="Upload and install a signed driver package via pnputil")
    p_swap.add_argument("driver", help="Driver name (e.g. ApplePower, AppleAgx, AppleAudio)")
    p_swap.add_argument("--pkg-dir", default=None, help="Explicit directory containing .sys/.inf/.cat")
    p_swap.add_argument("--signed-root", default=str(DEFAULT_SIGNED_ROOT))
    p_swap.add_argument("--stage-dir", default="C:\\AsiWinStage")
    p_swap.add_argument("--reboot", action="store_true", help="Reboot Windows cleanly after install")
    p_swap.add_argument("--force", action="store_true", help="Force reboot if --reboot is set")

    p_pb = sub.add_parser(
        "push-boot",
        help="Atomically deploy boot.bin, boot.wim, or any WINESP file over VLink with SHA-256 verification",
    )
    p_pb.add_argument("local_file", help="Local boot payload file (e.g. boot.bin or boot.wim)")
    p_pb.add_argument(
        "--target",
        default="m1n1\\boot.bin",
        help="Relative WINESP destination path or preset (default: m1n1\\boot.bin; e.g. sources\\boot.wim, boot.bin, boot.wim)",
    )
    p_pb.add_argument("--drive", default="S:", help="Temporary drive letter for WINESP mount (default: S:)")
    p_pb.add_argument("--reboot", action="store_true", help="Cleanly reboot guest after verified atomic swap")
    p_pb.add_argument("--timeout", type=float, default=180.0, help="Remote command timeout in seconds (default: 180)")
    p_pb.add_argument("--chunk-size", type=int, default=VLINK_DEFAULT_CHUNK)
    p_pb.add_argument("--progress", action="store_true", help="Print upload throughput & ETA to stderr")

    p_vhdx = sub.add_parser("test-vhdx", help="Create 1-shot Differencing VHDX and arm BCD bootsequence")
    p_vhdx.add_argument("--parent", default="C:\\AsiWin\\golden.vhdx", help="Golden parent VHDX path")
    p_vhdx.add_argument("--diff", default="C:\\AsiWin\\test_diff.vhdx", help="1-shot differencing VHDX path")
    p_vhdx.add_argument("--driver", default=None, help="Optional driver to upload and offline-inject into diff VHDX")
    p_vhdx.add_argument("--pkg-dir", default=None, help="Explicit driver package dir")
    p_vhdx.add_argument("--signed-root", default=str(DEFAULT_SIGNED_ROOT))
    p_vhdx.add_argument("--bcd-guid", default=None, help="Existing {vhdx-test} BCD GUID (otherwise invokes setup_4entry_bcd.cmd)")
    p_vhdx.add_argument("--reboot", action="store_true", help="Trigger reboot into 1-shot VHDX immediately")

    p_rb = sub.add_parser("rollback", help="Clear 1-shot bootsequence and/or remove staged driver")
    p_rb.add_argument("--driver-inf", default=None, help="Published OEM INF to uninstall (e.g. oem12.inf)")
    p_rb.add_argument("--clear-bootsequence", action="store_true", help="Remove {bootmgr} bootsequence")
    p_rb.add_argument("--reboot", action="store_true", help="Reboot into Golden {default} OS")

    p_sac = sub.add_parser("sac", help="Connect to Windows EMS/SAC serial console")
    p_sac.add_argument("--sac-dev", default=default_sac_dev)
    p_sac.add_argument("--cmd", default=None, help="Send one non-interactive SAC command and print reply")
    p_sac.add_argument("--timeout", type=float, default=3.0)
    p_sac.add_argument("--baud", type=int, default=115200)

    p_kd = sub.add_parser("kd-bridge", help="Bridge USB-C KD serial port to local TCP socket for WinDbg")
    p_kd.add_argument("--kd-dev", default=default_kd_dev)
    p_kd.add_argument("--listen", default="127.0.0.1:50000", help="Local TCP bind address (host:port)")
    p_kd.add_argument("--baud", type=int, default=115200)

    return ap


def main(argv: list[str] | None = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)
    dispatch = {
        "ping": cmd_ping,
        "exec": cmd_exec,
        "upload": cmd_upload,
        "download": cmd_download,
        "diag": cmd_diag,
        "swap-driver": cmd_swap_driver,
        "push-boot": cmd_push_boot,
        "test-vhdx": cmd_test_vhdx,
        "rollback": cmd_rollback,
        "sac": cmd_sac,
        "kd-bridge": cmd_kd_bridge,
    }
    return dispatch[args.subcmd](args)


if __name__ == "__main__":
    raise SystemExit(main())
