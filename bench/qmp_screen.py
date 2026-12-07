#!/usr/bin/env python3
"""
QMP Client & Headless Framebuffer Capture/Analysis Utility.

Drives QEMU's QMP Unix socket (`screendump`, `query-status`, `human-monitor-command`)
so screenshots work completely headless (`-device ramfb -display none`) without
needing a Cocoa window or stealing focus on macOS.
"""
from __future__ import annotations

import hashlib
import json
import socket
import subprocess
import time
from pathlib import Path
from typing import Any


class QmpError(RuntimeError):
    """Raised when a QMP handshake or command fails."""


class QmpClient:
    """Minimal synchronous JSON-line QMP client over a Unix domain socket."""

    def __init__(self, sock_path: Path, timeout: float = 10.0) -> None:
        self.sock_path = Path(sock_path)
        self.timeout = timeout
        self._sock: socket.socket | None = None
        self._buf = b""

    def connect(self, wait_seconds: float = 10.0) -> dict[str, Any]:
        deadline = time.monotonic() + wait_seconds
        last_err: Exception | None = None
        while time.monotonic() < deadline:
            if self.sock_path.exists():
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.settimeout(self.timeout)
                try:
                    s.connect(str(self.sock_path))
                    self._sock = s
                    greeting = self._recv_json()
                    if "QMP" not in greeting:
                        raise QmpError(f"Unexpected QMP greeting: {greeting}")
                    self.execute("qmp_capabilities")
                    return greeting
                except OSError as exc:
                    last_err = exc
                    s.close()
            time.sleep(0.1)
        raise QmpError(f"Failed to connect to QMP socket {self.sock_path}: {last_err}")

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None

    def __enter__(self) -> "QmpClient":
        self.connect()
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    def _recv_json(self) -> dict[str, Any]:
        assert self._sock is not None
        while b"\n" not in self._buf:
            chunk = self._sock.recv(65536)
            if not chunk:
                raise QmpError("QMP socket closed unexpectedly")
            self._buf += chunk
        line, self._buf = self._buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8", errors="replace"))

    def execute(self, command: str, arguments: dict[str, Any] | None = None) -> Any:
        if self._sock is None:
            raise QmpError("QMP client is not connected")
        payload: dict[str, Any] = {"execute": command}
        if arguments:
            payload["arguments"] = arguments
        raw = (json.dumps(payload) + "\n").encode("utf-8")
        self._sock.sendall(raw)
        while True:
            msg = self._recv_json()
            if "event" in msg:
                # Ignore asynchronous QMP events while waiting for command return.
                continue
            if "error" in msg:
                raise QmpError(f"QMP command '{command}' error: {msg['error']}")
            if "return" in msg:
                return msg["return"]

    def hmp(self, command_line: str) -> str:
        res = self.execute("human-monitor-command", {"command-line": command_line})
        return str(res)

    def screendump(self, ppm_path: Path) -> None:
        self.execute("screendump", {"filename": str(ppm_path)})

    def query_status(self) -> dict[str, Any]:
        return dict(self.execute("query-status"))


def parse_ppm_p6(ppm_path: Path) -> tuple[int, int, int, bytes]:
    """Parse a binary P6 PPM file into (width, height, maxval, rgb_bytes)."""
    data = ppm_path.read_bytes()
    n = len(data)
    pos = 0

    def next_token() -> bytes:
        nonlocal pos
        while pos < n:
            b = data[pos]
            if b in b" \t\r\n":
                pos += 1
            elif b == ord("#"):
                while pos < n and data[pos] != ord("\n"):
                    pos += 1
            else:
                break
        start = pos
        while pos < n and data[pos] not in b" \t\r\n#":
            pos += 1
        return data[start:pos]

    magic = next_token()
    if magic != b"P6":
        raise ValueError(f"Unsupported PPM magic {magic!r} in {ppm_path}")
    width = int(next_token())
    height = int(next_token())
    maxval = int(next_token())
    # Exactly one single whitespace character separates header from raw RGB bytes
    if pos < n and data[pos] in b" \t\r\n":
        pos += 1
    expected = width * height * 3
    pixels = data[pos : pos + expected]
    if len(pixels) < expected:
        raise ValueError(f"Truncated PPM data: got {len(pixels)}, expected {expected}")
    return width, height, maxval, pixels


def analyze_ppm(ppm_path: Path, black_threshold: int = 8) -> dict[str, Any]:
    """Compute framebuffer telemetry directly from raw PPM RGB pixels (stdlib only)."""
    width, height, maxval, pixels = parse_ppm_p6(ppm_path)
    total_pixels = width * height
    sha256 = hashlib.sha256(pixels).hexdigest()

    # Fast stride sampling + exact non-black scan using memoryview slices
    mv = memoryview(pixels)
    non_black = 0
    luma_sum = 0
    unique_colors: set[tuple[int, int, int]] = set()

    # Sample stride for huge screens while staying exact for typical <= 1920x1200 screens
    step_px = 1 if total_pixels <= 1920 * 1200 else 4
    sampled = 0
    for idx in range(0, total_pixels * 3, step_px * 3):
        r = mv[idx]
        g = mv[idx + 1]
        b = mv[idx + 2]
        sampled += 1
        if r > black_threshold or g > black_threshold or b > black_threshold:
            non_black += 1
        luma_sum += (r * 299 + g * 587 + b * 114) // 1000
        if len(unique_colors) < 512:
            # Quantize slightly to count distinct palette/UI shades without blowing up memory
            unique_colors.add((r >> 3, g >> 3, b >> 3))

    non_black_ratio = (non_black / sampled) if sampled else 0.0
    mean_luma = (luma_sum / sampled) if sampled else 0.0

    # Heuristic classification of screen state
    if non_black == 0:
        screen_state = "black"
    elif non_black_ratio < 0.002:
        screen_state = "minimal_text_or_cursor"
    elif non_black_ratio >= 0.40 and len(unique_colors) >= 64 and mean_luma >= 40.0:
        screen_state = "windows_gui"
    elif len(unique_colors) >= 8 or non_black_ratio >= 0.02:
        screen_state = "graphical_active"
    else:
        screen_state = "boot_console_or_logo"

    return {
        "width": width,
        "height": height,
        "maxval": maxval,
        "sampled_pixels": sampled,
        "non_black_pixels": non_black,
        "non_black_ratio": round(non_black_ratio, 6),
        "mean_luma": round(mean_luma, 2),
        "unique_quantized_colors": len(unique_colors),
        "is_non_black": non_black > 0,
        "screen_state": screen_state,
        "sha256": sha256[:16],
    }


def ppm_to_png(ppm_path: Path, png_path: Path) -> Path:
    """Convert PPM to PNG using macOS built-in sips."""
    png_path.parent.mkdir(parents=True, exist_ok=True)
    res = subprocess.run(
        ["/usr/bin/sips", "-s", "format", "png", str(ppm_path), "--out", str(png_path)],
        capture_output=True,
        text=True,
        timeout=15,
    )
    if res.returncode != 0 or not png_path.exists():
        raise RuntimeError(f"sips PPM->PNG failed: {res.stderr.strip() or res.stdout.strip()}")
    return png_path


def capture_screenshot(
    qmp: QmpClient,
    out_png: Path,
    keep_ppm: bool = False,
    wake_key: bool = False,
) -> dict[str, Any]:
    """Capture a headless QMP screendump, analyze pixels, and save PNG."""
    if wake_key:
        try:
            qmp.hmp("sendkey ctrl")
        except QmpError:
            pass
    ppm_path = out_png.with_suffix(".ppm")
    t0 = time.monotonic()
    qmp.screendump(ppm_path)
    metrics = analyze_ppm(ppm_path)
    ppm_to_png(ppm_path, out_png)
    if not keep_ppm:
        try:
            ppm_path.unlink()
        except OSError:
            pass
    metrics["png_path"] = str(out_png)
    metrics["png_bytes"] = out_png.stat().st_size
    metrics["capture_ms"] = round((time.monotonic() - t0) * 1000.0, 1)
    return metrics
