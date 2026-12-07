#!/usr/bin/env python3
"""Generate and verify a crisp Windows 11 Fluent 4-pane .VolumeIcon.icns for Apple Silicon Startup Options.

Creates all standard macOS iconset resolutions (16x16 through 512x512@2x = 1024x1024)
with 2x supersampled anti-aliasing and compiles them via macOS `iconutil -c icns`
(with a pure-Python PNG-in-ICNS fallback if `iconutil` is unavailable).
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

from PIL import Image, ImageDraw

ICNS_MAGIC = b"icns"

# Standard macOS iconset PNG filenames and pixel sizes.
ICONSET_SPECS: tuple[tuple[str, int], ...] = (
    ("icon_16x16.png", 16),
    ("icon_16x16@2x.png", 32),
    ("icon_32x32.png", 32),
    ("icon_32x32@2x.png", 64),
    ("icon_128x128.png", 128),
    ("icon_128x128@2x.png", 256),
    ("icon_256x256.png", 256),
    ("icon_256x256@2x.png", 512),
    ("icon_512x512.png", 512),
    ("icon_512x512@2x.png", 1024),
)

# Mapping from pixel size to PNG-capable ICNS chunk OSType (used for pure-Python fallback).
FALLBACK_ICNS_CHUNKS: tuple[tuple[bytes, int], ...] = (
    (b"icp4", 16),
    (b"icp5", 32),
    (b"ic11", 32),
    (b"icp6", 64),
    (b"ic12", 64),
    (b"ic07", 128),
    (b"ic13", 256),
    (b"ic08", 256),
    (b"ic14", 512),
    (b"ic09", 512),
    (b"ic10", 1024),
)

# Required high-resolution chunks for crisp Apple Silicon 1TR Startup Options rendering.
REQUIRED_RETINA_CHUNKS: frozenset[bytes] = frozenset({b"ic08", b"ic09", b"ic10"})


@dataclass(frozen=True)
class IcnsValidationResult:
    path: Path
    file_size: int
    chunk_types: tuple[bytes, ...]
    png_chunk_count: int


def _lerp(a: float, b: float, t: float) -> int:
    return max(0, min(255, int(round(a + (b - a) * t))))


def render_windows11_logo(size: int = 1024) -> Image.Image:
    """Render a crisp Windows 11 Fluent 4-pane blue logo on a transparent canvas.

    Uses 2x supersampling + LANCZOS downsampling for smooth anti-aliased edges on
    Apple Silicon's dark Startup Options boot picker background.
    """
    if size < 16:
        raise ValueError(f"icon size too small: {size}")

    hi = size * 2
    # Official Windows 11 Fluent diagonal blue gradient from top-left (#54D8FF)
    # through mid-azure (#189EF4) to deep Fluent blue (#0067C0) at bottom-right.
    c_tl = (0x54, 0xD8, 0xFF)
    c_mid = (0x18, 0x9E, 0xF4)
    c_br = (0x00, 0x67, 0xC0)

    grad = Image.new("RGBA", (hi, hi), (0, 0, 0, 0))
    px = grad.load()
    denom = float(2 * (hi - 1))

    # Build smooth diagonal gradient in RGBA.
    for y in range(hi):
        yf = float(y)
        for x in range(hi):
            t = (float(x) + yf) / denom
            if t <= 0.5:
                u = t * 2.0
                r = _lerp(c_tl[0], c_mid[0], u)
                g = _lerp(c_tl[1], c_mid[1], u)
                b = _lerp(c_tl[2], c_mid[2], u)
            else:
                u = (t - 0.5) * 2.0
                r = _lerp(c_mid[0], c_br[0], u)
                g = _lerp(c_mid[1], c_br[1], u)
                b = _lerp(c_mid[2], c_br[2], u)
            px[x, y] = (r, g, b, 255)

    # Mask: 4 clean Fluent panes inside a balanced Apple-picker margin (~11.5% each side).
    mask = Image.new("L", (hi, hi), 0)
    draw = ImageDraw.Draw(mask)

    margin = int(round(hi * 0.115))
    inner = hi - 2 * margin
    gap = max(2, int(round(inner * 0.052)))
    pane = (inner - gap) // 2
    # Re-center if rounding leaves 1px remainder.
    total_span = 2 * pane + gap
    origin = (hi - total_span) // 2
    radius = max(1, int(round(pane * 0.085)))

    rects = (
        # Top-left
        (origin, origin, origin + pane - 1, origin + pane - 1),
        # Top-right
        (origin + pane + gap, origin, origin + 2 * pane + gap - 1, origin + pane - 1),
        # Bottom-left
        (origin, origin + pane + gap, origin + pane - 1, origin + 2 * pane + gap - 1),
        # Bottom-right
        (
            origin + pane + gap,
            origin + pane + gap,
            origin + 2 * pane + gap - 1,
            origin + 2 * pane + gap - 1,
        ),
    )

    for rect in rects:
        draw.rounded_rectangle(rect, radius=radius, fill=255)

    # Apply subtle per-pane top sheen so the 4 tiles pop crisply against dark 1TR UI.
    sheen = Image.new("RGBA", (hi, hi), (0, 0, 0, 0))
    sheen_draw = ImageDraw.Draw(sheen)
    border_w = max(2, int(round(hi * 0.004)))
    for idx, rect in enumerate(rects):
        # Slightly brighter specular rim on upper panes.
        alpha = 46 if idx < 2 else 28
        sheen_draw.rounded_rectangle(
            rect,
            radius=radius,
            outline=(255, 255, 255, alpha),
            width=border_w,
        )

    out = Image.new("RGBA", (hi, hi), (0, 0, 0, 0))
    out.paste(grad, (0, 0), mask)
    sheen_masked = Image.new("RGBA", (hi, hi), (0, 0, 0, 0))
    sheen_masked.paste(sheen, (0, 0), mask)
    out = Image.alpha_composite(out, sheen_masked)

    return out.resize((size, size), Image.Resampling.LANCZOS)


def _pack_icns_fallback(images_by_size: dict[int, bytes], output_path: Path) -> None:
    """Pure-Python ICNS builder embedding PNG chunks when `iconutil` is absent."""
    chunks: list[bytes] = []
    for chunk_type, px_size in FALLBACK_ICNS_CHUNKS:
        png_bytes = images_by_size[px_size]
        chunk_len = 8 + len(png_bytes)
        chunks.append(struct.pack(">4sI", chunk_type, chunk_len) + png_bytes)
    body = b"".join(chunks)
    total_len = 8 + len(body)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(struct.pack(">4sI", ICNS_MAGIC, total_len) + body)


def generate_icns(output_path: Path, *, preview_png: Path | None = None) -> IcnsValidationResult:
    """Generate `Windows11VolumeIcon.icns` and validate the resulting ICNS file."""
    output_path = Path(output_path)
    output_path.parent.mkdir(parents=True, exist_ok=True)

    master = render_windows11_logo(1024)
    if preview_png is not None:
        preview_png = Path(preview_png)
        preview_png.parent.mkdir(parents=True, exist_ok=True)
        master.save(preview_png, format="PNG")

    iconutil_bin = shutil.which("iconutil")
    with tempfile.TemporaryDirectory(prefix="win11_icns_") as tmp:
        iconset_dir = Path(tmp) / "Windows11.iconset"
        iconset_dir.mkdir(parents=True, exist_ok=True)

        png_by_size: dict[int, bytes] = {}
        for filename, px_size in ICONSET_SPECS:
            if px_size not in png_by_size:
                resized = (
                    master
                    if px_size == 1024
                    else master.resize((px_size, px_size), Image.Resampling.LANCZOS)
                )
                tmp_png = iconset_dir / filename
                resized.save(tmp_png, format="PNG")
                png_by_size[px_size] = tmp_png.read_bytes()
            else:
                (iconset_dir / filename).write_bytes(png_by_size[px_size])

        if iconutil_bin:
            subprocess.run(
                [iconutil_bin, "-c", "icns", str(iconset_dir), "-o", str(output_path)],
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
        else:
            _pack_icns_fallback(png_by_size, output_path)

    return verify_icns(output_path)


def verify_icns(path: Path) -> IcnsValidationResult:
    """Validate an Apple .icns file (magic, total length, chunk framing, Retina PNGs)."""
    path = Path(path)
    if not path.is_file():
        raise ValueError(f"ICNS file not found: {path}")

    data = path.read_bytes()
    if len(data) < 16:
        raise ValueError(f"ICNS file too small ({len(data)} bytes): {path}")

    magic, declared_len = struct.unpack_from(">4sI", data, 0)
    if magic != ICNS_MAGIC:
        raise ValueError(f"Invalid ICNS magic {magic!r} (expected {ICNS_MAGIC!r})")
    if declared_len != len(data):
        raise ValueError(
            f"ICNS declared length {declared_len} != actual file size {len(data)}"
        )

    offset = 8
    chunk_types: list[bytes] = []
    png_chunk_count = 0
    png_sig = b"\x89PNG\r\n\x1a\n"

    while offset < len(data):
        if offset + 8 > len(data):
            raise ValueError(f"Truncated ICNS chunk header at offset {offset}")
        ctype, clen = struct.unpack_from(">4sI", data, offset)
        if clen < 8 or offset + clen > len(data):
            raise ValueError(
                f"Invalid ICNS chunk {ctype!r} length {clen} at offset {offset}"
            )
        payload = data[offset + 8 : offset + clen]
        chunk_types.append(ctype)
        if payload.startswith(png_sig):
            png_chunk_count += 1
        offset += clen

    found_set = set(chunk_types)
    missing_retina = sorted(
        c.decode("ascii", errors="replace") for c in (REQUIRED_RETINA_CHUNKS - found_set)
    )
    if missing_retina:
        raise ValueError(
            f"ICNS missing required high-res chunks: {', '.join(missing_retina)}"
        )
    if png_chunk_count < 3:
        raise ValueError(
            f"ICNS expected >=3 embedded PNG chunks, found {png_chunk_count}"
        )

    return IcnsValidationResult(
        path=path,
        file_size=len(data),
        chunk_types=tuple(chunk_types),
        png_chunk_count=png_chunk_count,
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate/verify Windows 11 .VolumeIcon.icns for Apple Silicon Startup Options."
    )
    default_out = Path(__file__).resolve().parent / "Windows11VolumeIcon.icns"
    parser.add_argument(
        "--output",
        type=Path,
        default=default_out,
        help=f"Output .icns path (default: {default_out})",
    )
    parser.add_argument(
        "--preview-png",
        type=Path,
        default=None,
        help="Optional 1024x1024 PNG preview output path",
    )
    parser.add_argument(
        "--verify-only",
        action="store_true",
        help="Only verify an existing .icns file without regenerating it",
    )
    args = parser.parse_args(argv)

    if args.verify_only:
        res = verify_icns(args.output)
    else:
        res = generate_icns(args.output, preview_png=args.preview_png)

    chunk_list = ", ".join(c.decode("ascii", errors="replace") for c in res.chunk_types)
    print(
        f"ICNS VERIFIED: {res.path} ({res.file_size:,} bytes, "
        f"{len(res.chunk_types)} chunks [{chunk_list}], {res.png_chunk_count} PNGs)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
