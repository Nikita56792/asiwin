#!/usr/bin/env python3
"""
AsiWin Wave22 Live Hardware Media & Radio Test Artifact Extractor
=================================================================
Connects to the live MacBook Air M2 running WinPE via USB-C Port 0 m1n1 proxy
(`/dev/cu.usbmodem*1`), captures:
  1. Retina 2560x1664 shadow framebuffer (`0xBD0000000`) -> PNG screenshot
  2. Uncompressed 4 KiB page-tagged `ASWMNF01` / `ASWPAG01` artifact bundle
     held resident in WinPE RAM by `asiwin_diag.exe --hw-media-test`:
       - `asiwin_hwtest.log`
       - `asiwin_mic_rec.wav` (15s 48 kHz mono 16-bit PCM recorded while music played)
       - `asiwin_photo.nv12` (converted automatically to PNG via ffmpeg)
       - `asiwin_video.nv12` (converted automatically to MP4 via ffmpeg)
  3. Runs objective acoustic verification on `asiwin_mic_rec.wav`:
       - Duration, sample rate, Peak, RMS dBFS, DC offset, non-zero %
       - Band energy & normalized cross-correlation envelope against
         `/Volumes/w11-dev/images/test-media/cold_air_15s.wav`

STRICT SAFETY:
  - Read-only `iface.readmem()` over USB-C Port 0 proxy ONLY.
  - NEVER imports `m1n1.setup` or `m1n1.hw.pmu`.
  - NEVER writes to NVMe, APFS, NVRAM, PMU, or guest memory.
"""

from __future__ import annotations

import argparse
import array
import glob
import json
import math
import os
import struct
import subprocess
import sys
import time
import wave
import zlib
from pathlib import Path
from typing import Dict, List, Optional, Tuple

def _discover_usbmodem_dev(env_var: str, suffix: str, fallback: str) -> str:
    override = os.environ.get(env_var, "").strip()
    if override:
        return override
    matches = sorted(glob.glob(f"/dev/cu.usbmodem*{suffix}"))
    return matches[0] if matches else fallback


M1N1_PROXYCLIENT = "/Volumes/w11-dev/m1n1/unified-m1n1-win/proxyclient"
DEFAULT_DEV = _discover_usbmodem_dev("ASIWIN_M1N1_DEV", "1", "/dev/cu.usbmodemASIWIN0001")
DEFAULT_REF_WAV = "/Volumes/w11-dev/images/test-media/cold_air_15s.wav"

FB_ADDR = 0xBD0000000
FB_W = 2560
FB_H = 1664
FB_SIZE = FB_W * FB_H * 4

MNF_MAGIC = b"ASWMNF01"
PAG_MAGIC = b"ASWPAG01"
PAGE_SIZE = 4096
PAGE_HDR_SIZE = 32
PAGE_PAYLOAD_CAP = PAGE_SIZE - PAGE_HDR_SIZE


def connect_m1n1(dev_path: str):
    sys.path.insert(0, M1N1_PROXYCLIENT)
    from m1n1.proxy import UartInterface  # type: ignore

    iface = UartInterface(dev_path)
    for attempt in range(3):
        try:
            iface.nop()
            return iface
        except Exception as exc:
            print(f"[CONNECT] Sync attempt {attempt + 1} flushed ({exc}), retrying...")
            time.sleep(0.3)
            iface.reset_input_buffer()
    iface.nop()
    return iface


def capture_framebuffer(iface, out_png: Path) -> bool:
    t0 = time.time()
    print(f"[FB] Reading {FB_W}x{FB_H} BGRX shadow framebuffer @ 0x{FB_ADDR:x} ({FB_SIZE // (1024*1024)} MiB)...")
    raw = iface.readmem(FB_ADDR, FB_SIZE)
    dt = time.time() - t0
    print(f"[FB] Read {len(raw)} bytes in {dt:.2f}s ({len(raw)/(1024*1024)/max(dt,1e-3):.1f} MiB/s)")
    if len(raw) != FB_SIZE:
        print(f"[FB] WARNING: short read {len(raw)} != {FB_SIZE}")
        return False

    # Convert BGRX -> RGB PPM and sips -> PNG
    ppm_path = out_png.with_suffix(".ppm")
    mv = memoryview(raw)
    rgb = bytearray(FB_W * FB_H * 3)
    rgb[0::3] = mv[2::4]
    rgb[1::3] = mv[1::4]
    rgb[2::3] = mv[0::4]
    with open(ppm_path, "wb") as f:
        f.write(f"P6\n{FB_W} {FB_H}\n255\n".encode("ascii"))
        f.write(rgb)
    subprocess.run(["sips", "-s", "format", "png", str(ppm_path), "--out", str(out_png)],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ppm_path.unlink(missing_ok=True)
    print(f"[FB] Saved Retina screenshot -> {out_png}")
    return True


def build_scan_order(ram_base: int, ram_size: int, chunk_size: int, hot_start: int) -> List[int]:
    """Scan symmetrically outward from hot_start (where Windows ARM64 allocates VirtualAlloc)."""
    addrs = list(range(ram_base, ram_base + ram_size, chunk_size))
    addrs.sort(key=lambda a: abs(a - hot_start))
    return addrs


def parse_manifest(page: bytes) -> Optional[dict]:
    if len(page) < PAGE_SIZE or page[:8] != MNF_MAGIC:
        return None
    session_tag, file_count, total_data_pages, header_crc32, _, _ = struct.unpack_from("<IIIIII", page, 8)
    if file_count == 0 or file_count > 16:
        return None
    entries_blob = page[32:32 + file_count * 64]
    calc_crc = zlib.crc32(entries_blob) & 0xFFFFFFFF
    if calc_crc != header_crc32:
        return None
    files = {}
    for i in range(file_count):
        off = 32 + i * 64
        fid, total_bytes, total_pages, file_crc32 = struct.unpack_from("<IIII", page, off)
        raw_name = page[off + 16:off + 64]
        name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
        if not name or total_pages == 0 or total_pages > 65536:
            continue
        files[fid] = {
            "file_id": fid,
            "total_bytes": total_bytes,
            "total_pages": total_pages,
            "file_crc32": file_crc32,
            "filename": name,
        }
    if not files:
        return None
    return {
        "session_tag": session_tag,
        "file_count": len(files),
        "total_data_pages": total_data_pages,
        "files": files,
    }


def scan_and_extract_artifacts(
    iface,
    out_dir: Path,
    ram_base: int,
    ram_size: int,
    hot_start: int,
    max_scan_mib: int,
) -> dict:
    chunk_size = 4 * 1024 * 1024  # 4 MiB chunks (~0.29s each)
    scan_addrs = build_scan_order(ram_base, ram_size, chunk_size, hot_start)

    manifest: Optional[dict] = None
    pages_by_file: Dict[int, Dict[int, bytes]] = {}
    scanned_mib = 0
    t0 = time.time()

    def is_complete() -> bool:
        if not manifest:
            return False
        for fid, meta in manifest["files"].items():
            got = len(pages_by_file.get(fid, {}))
            if got < meta["total_pages"]:
                return False
        return True

    def progress_str() -> str:
        if not manifest:
            found_any = sum(len(v) for v in pages_by_file.values())
            return f"manifest=NOT_YET raw_pages={found_any}"
        parts = []
        for fid, meta in sorted(manifest["files"].items()):
            got = len(pages_by_file.get(fid, {}))
            parts.append(f"{meta['filename']}:{got}/{meta['total_pages']}")
        return " ".join(parts)

    print(f"[RAM] Scanning up to {max_scan_mib} MiB (hot_start=0x{hot_start:x}, range=0x{ram_base:x}..0x{ram_base+ram_size:x})...")

    for addr in scan_addrs:
        if scanned_mib >= max_scan_mib:
            break
        data = iface.readmem(addr, chunk_size)
        scanned_mib += chunk_size // (1024 * 1024)

        # Fast check before scanning 4 KiB page boundaries
        if MNF_MAGIC in data:
            pos = 0
            while True:
                idx = data.find(MNF_MAGIC, pos)
                if idx < 0:
                    break
                if (idx & 0xFFF) == 0 and idx + PAGE_SIZE <= len(data):
                    m = parse_manifest(data[idx:idx + PAGE_SIZE])
                    if m is not None:
                        if manifest is None or m["session_tag"] != manifest["session_tag"]:
                            manifest = m
                            print(f"[RAM] Found ASWMNF01 @ 0x{addr + idx:x} tag=0x{m['session_tag']:08X} files={m['file_count']} total_pages={m['total_data_pages']}")
                            for fid, fm in sorted(m["files"].items()):
                                print(f"      file_id={fid} name={fm['filename']} bytes={fm['total_bytes']} pages={fm['total_pages']} crc32=0x{fm['file_crc32']:08X}")
                pos = idx + 8

        if PAG_MAGIC in data:
            pos = 0
            while True:
                idx = data.find(PAG_MAGIC, pos)
                if idx < 0:
                    break
                if (idx & 0xFFF) == 0 and idx + PAGE_SIZE <= len(data):
                    hdr = data[idx:idx + PAGE_HDR_SIZE]
                    tag, fid, pidx, tpages, plen, pcrc = struct.unpack_from("<IIIIII", hdr, 8)
                    if 1 <= plen <= PAGE_PAYLOAD_CAP and pidx < tpages and tpages <= 65536:
                        if manifest is None or tag == manifest["session_tag"]:
                            payload = data[idx + PAGE_HDR_SIZE:idx + PAGE_HDR_SIZE + plen]
                            if (zlib.crc32(payload) & 0xFFFFFFFF) == pcrc:
                                fdict = pages_by_file.setdefault(fid, {})
                                if pidx not in fdict:
                                    fdict[pidx] = bytes(payload)
                pos = idx + 8

        if scanned_mib % 64 == 0 or is_complete():
            dt = time.time() - t0
            print(f"[RAM] Scanned {scanned_mib:4d} MiB in {dt:5.1f}s (@ 0x{addr:x}) | {progress_str()}")

        if is_complete():
            print(f"[RAM] 100% of manifest pages collected after {scanned_mib} MiB in {time.time()-t0:.2f}s! Stopping early.")
            break

    extracted = {}
    if manifest:
        for fid, meta in sorted(manifest["files"].items()):
            fdict = pages_by_file.get(fid, {})
            total_p = meta["total_pages"]
            missing = [p for p in range(total_p) if p not in fdict]
            buf = bytearray()
            for p in range(total_p):
                if p in fdict:
                    buf.extend(fdict[p])
                else:
                    buf.extend(b"\x00" * PAGE_PAYLOAD_CAP)
            trimmed = bytes(buf[:meta["total_bytes"]])
            crc = zlib.crc32(trimmed) & 0xFFFFFFFF
            crc_ok = (len(missing) == 0 and crc == meta["file_crc32"])
            out_path = out_dir / meta["filename"]
            out_path.write_bytes(trimmed)
            extracted[meta["filename"]] = {
                "path": str(out_path),
                "bytes": len(trimmed),
                "pages_got": len(fdict),
                "pages_total": total_p,
                "missing_pages": len(missing),
                "crc32_expected": f"0x{meta['file_crc32']:08X}",
                "crc32_actual": f"0x{crc:08X}",
                "crc_ok": crc_ok,
            }
            status = "BIT-EXACT OK" if crc_ok else f"PARTIAL (missing={len(missing)})"
            print(f"[OUT] {meta['filename']}: {len(trimmed)} bytes ({len(fdict)}/{total_p} pages) -> {status}")
    else:
        print("[RAM] WARNING: ASWMNF01 manifest page not found in scanned range!")
        for fid, fdict in sorted(pages_by_file.items()):
            print(f"      Orphan pages for file_id={fid}: {len(fdict)} pages")

    return {"manifest": manifest, "extracted": extracted, "scanned_mib": scanned_mib}


def analyze_mic_wav(mic_wav: Path, ref_wav: Optional[Path]) -> dict:
    print(f"\n[AUDIO-VERIFY] Analyzing {mic_wav}...")
    with wave.open(str(mic_wav), "rb") as w:
        nch = w.getnchannels()
        sw = w.getsampwidth()
        sr = w.getframerate()
        nframes = w.getnframes()
        raw = w.readframes(nframes)

    if sw != 2:
        return {"error": f"Unexpected sample width {sw}"}

    samples = array.array("h")
    samples.frombytes(raw)
    if sys.byteorder != "little":
        samples.byteswap()

    # Mix to mono if multi-channel
    if nch > 1:
        mono = [sum(samples[i:i+nch]) / nch for i in range(0, len(samples), nch)]
    else:
        mono = list(samples)

    n = len(mono)
    dur_s = n / float(sr) if sr else 0.0
    if n == 0:
        return {"error": "Empty WAV"}

    mean = sum(mono) / n
    centered = [x - mean for x in mono]
    peak = max(abs(x) for x in mono)
    rms = math.sqrt(sum(x * x for x in centered) / n)
    rms_dbfs = 20.0 * math.log10(max(rms, 1e-9) / 32768.0)
    peak_dbfs = 20.0 * math.log10(max(peak, 1e-9) / 32768.0)
    nonzero = sum(1 for x in mono if x != 0)
    nonzero_pct = 100.0 * nonzero / n

    # 1-second RMS envelope (15 bins)
    sec_env = []
    for s in range(int(dur_s)):
        seg = centered[s * sr:(s + 1) * sr]
        if seg:
            r = math.sqrt(sum(x * x for x in seg) / len(seg))
            sec_env.append(round(20.0 * math.log10(max(r, 1e-9) / 32768.0), 2))

    # 50 ms RMS envelope for cross-correlation with reference track
    win = max(1, sr // 20)  # 20 Hz envelope
    mic_env = [math.sqrt(sum(x * x for x in centered[i:i+win]) / win)
               for i in range(0, n - win + 1, win)]

    corr_best = None
    corr_lag_ms = None
    if ref_wav and ref_wav.is_file():
        with wave.open(str(ref_wav), "rb") as rw:
            rnch = rw.getnchannels()
            rsr = rw.getframerate()
            rnframes = rw.getnframes()
            rraw = rw.readframes(rnframes)
        rsamp = array.array("h")
        rsamp.frombytes(rraw)
        if sys.byteorder != "little":
            rsamp.byteswap()
        if rnch > 1:
            rmono = [(rsamp[i] + rsamp[i+1]) * 0.5 for i in range(0, len(rsamp) - 1, rnch)]
        else:
            rmono = list(rsamp)
        rwin = max(1, rsr // 20)
        ref_env = [math.sqrt(sum(x * x for x in rmono[i:i+rwin]) / rwin)
                   for i in range(0, len(rmono) - rwin + 1, rwin)]

        # Normalized Pearson correlation across lags -2.0s .. +2.0s (step 50ms)
        best_r = -2.0
        best_lag = 0
        for lag in range(-40, 41):
            a_start = max(0, lag)
            b_start = max(0, -lag)
            length = min(len(mic_env) - a_start, len(ref_env) - b_start)
            if length < 40:
                continue
            a = mic_env[a_start:a_start + length]
            b = ref_env[b_start:b_start + length]
            ma = sum(a) / length
            mb = sum(b) / length
            num = sum((x - ma) * (y - mb) for x, y in zip(a, b))
            da = math.sqrt(sum((x - ma) ** 2 for x in a))
            db = math.sqrt(sum((y - mb) ** 2 for y in b))
            if da > 1e-9 and db > 1e-9:
                r = num / (da * db)
                if r > best_r:
                    best_r = r
                    best_lag = lag * 50
        if best_r > -1.5:
            corr_best = round(best_r, 4)
            corr_lag_ms = best_lag

    res = {
        "channels": nch,
        "sample_rate": sr,
        "frames": nframes,
        "duration_s": round(dur_s, 3),
        "peak_pcm16": int(peak),
        "peak_dbfs": round(peak_dbfs, 2),
        "rms_pcm16": round(rms, 2),
        "rms_dbfs": round(rms_dbfs, 2),
        "dc_offset": round(mean, 2),
        "nonzero_pct": round(nonzero_pct, 2),
        "per_sec_rms_dbfs": sec_env,
        "envelope_corr_with_cold_air": corr_best,
        "envelope_corr_lag_ms": corr_lag_ms,
    }
    print(f"[AUDIO-VERIFY] {dur_s:.2f}s @ {sr}Hz {nch}ch | peak={peak} ({peak_dbfs:.1f} dBFS) | rms={rms:.1f} ({rms_dbfs:.1f} dBFS) | dc={mean:.1f} | nonzero={nonzero_pct:.1f}%")
    if corr_best is not None:
        print(f"[AUDIO-VERIFY] Envelope correlation vs cold_air_15s.wav: r={corr_best:.4f} (lag={corr_lag_ms} ms)")
    return res


def convert_camera_nv12(out_dir: Path) -> dict:
    res = {}
    # Photo: asiwin_photo.nv12 + optional asiwin_photo.meta.json or filename convention
    for p in sorted(out_dir.glob("asiwin_photo*.nv12")):
        raw = p.read_bytes()
        # Infer dimensions from size (NV12 = W * H * 3 / 2)
        dims = {
            1920 * 1080 * 3 // 2: (1920, 1080),
            1280 * 720 * 3 // 2: (1280, 720),
            640 * 360 * 3 // 2: (640, 360),
            640 * 480 * 3 // 2: (640, 480),
        }
        w, h = dims.get(len(raw), (1920, 1080))
        if len(raw) >= w * h * 3 // 2:
            png = out_dir / "asiwin_photo.png"
            subprocess.run([
                "ffmpeg", "-y", "-f", "rawvideo", "-pix_fmt", "nv12",
                "-s", f"{w}x{h}", "-i", str(p), str(png)
            ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            print(f"[CAM-CONVERT] Converted {p.name} ({w}x{h} NV12) -> {png}")
            res["photo_png"] = str(png)

    for v in sorted(out_dir.glob("asiwin_video*.nv12")):
        raw = v.read_bytes()
        # Try common frame sizes
        for w, h in [(640, 360), (960, 540), (1280, 720), (1920, 1080)]:
            fsz = w * h * 3 // 2
            if len(raw) >= fsz and len(raw) % fsz == 0:
                nframes = len(raw) // fsz
                mp4 = out_dir / "asiwin_video.mp4"
                subprocess.run([
                    "ffmpeg", "-y", "-f", "rawvideo", "-pix_fmt", "nv12",
                    "-s", f"{w}x{h}", "-r", "15", "-i", str(v),
                    "-c:v", "libx264", "-pix_fmt", "yuv420p", "-crf", "20", str(mp4)
                ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                print(f"[CAM-CONVERT] Converted {v.name} ({nframes} frames {w}x{h} NV12) -> {mp4}")
                res["video_mp4"] = str(mp4)
                res["video_frames"] = nframes
                break
    return res


def main() -> int:
    ap = argparse.ArgumentParser(description="Extract AsiWin wave22 live hardware test artifacts from M2 RAM")
    ap.add_argument("--dev", default=DEFAULT_DEV)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--ram-base", type=lambda x: int(x, 0), default=0x880000000)
    ap.add_argument("--ram-gb", type=int, default=8)
    ap.add_argument("--hot-start", type=lambda x: int(x, 0), default=0xA68000000)
    ap.add_argument("--max-scan-mib", type=int, default=1536)
    ap.add_argument("--ref-wav", default=DEFAULT_REF_WAV)
    ap.add_argument("--no-fb", action="store_true")
    args = ap.parse_args()

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    iface = connect_m1n1(args.dev)
    summary = {}

    if not args.no_fb:
        fb_png = out_dir / "screen_wave22_hwtest.png"
        summary["screenshot"] = str(fb_png) if capture_framebuffer(iface, fb_png) else None

    ram_res = scan_and_extract_artifacts(
        iface,
        out_dir=out_dir,
        ram_base=args.ram_base,
        ram_size=args.ram_gb * 1024 * 1024 * 1024,
        hot_start=args.hot_start,
        max_scan_mib=args.max_scan_mib,
    )
    summary["ram_extract"] = ram_res

    mic_wav = out_dir / "asiwin_mic_rec.wav"
    if mic_wav.is_file() and mic_wav.stat().st_size > 44:
        ref_path = Path(args.ref_wav) if args.ref_wav else None
        summary["audio_verify"] = analyze_mic_wav(mic_wav, ref_path)

    summary["camera_convert"] = convert_camera_nv12(out_dir)

    summary_path = out_dir / "hwtest_extract_summary.json"
    summary_path.write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(f"\n[DONE] Summary saved -> {summary_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
