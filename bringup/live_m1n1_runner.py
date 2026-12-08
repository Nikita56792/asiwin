#!/usr/bin/env python3
"""
Live RAM-Only USB-C m1n1 Proxy Runner for Apple Silicon (M2 Mac14,2 / M4 Mac16,13 / M4 Pro Mac16,7 / M4 Max Mac16,5).
STRICT SAFETY INVARIANTS:
  - NEVER imports m1n1.setup or m1n1.hw.pmu (zero PMU/SPMI/NVRAM writes).
  - NEVER writes to any /dev/disk* or persistent storage; strictly RAM-only.
  - Refuses non-/dev/cu.* serial devices.

Subcommands:
  scan            List candidate /dev/cu.usbmodem* m1n1 proxy ports
  probe           Connect to m1n1 proxy, read chip_id/board/DRAM/framebuffer/CPUs & save live ADT
  chainload       Safely chainload our unified-m1n1-win/build/m1n1.macho in RAM (zero disk writes)
  boot-uefi       Load ASI_WIN_EFI-{soc}-hvc.fd (+ optional winram.img) into RAM via m1n1 HV
"""
from __future__ import annotations

import argparse
import glob
import hashlib
import json
import os
import pathlib
import struct
import sys
import time
import zlib

W11_ROOT = pathlib.Path(__file__).resolve().parent.parent
W11_DEV = pathlib.Path("/Volumes/w11-dev")
M1N1_PROXYCLIENT = W11_DEV / "m1n1/asahi-m1n1/proxyclient"
UNIFIED_M1N1_MACHO = W11_DEV / "m1n1/unified-m1n1-win/build/m1n1.macho"

RD_MAGIC = b"WRAMDSK1"
RD_TRAILER = 4096
BLOCK_32M = 32 * 1024 * 1024


def assert_no_m1n1_setup() -> None:
    for banned in ("m1n1.setup", "m1n1.hw.pmu"):
        if banned in sys.modules:
            raise RuntimeError(f"SAFETY VIOLATION: banned module '{banned}' was imported!")


assert_no_m1n1_setup()


def identify_soc_profile(
    chip_id: int | None = None,
    model: str | None = None,
    compatible: list[str] | None = None,
) -> str:
    """Resolve canonical AsiWin SoC profile ('t8112', 't8132', 't6040', 't6041') from live ADT."""
    chip_map = {
        0x8112: "t8112",
        0x8132: "t8132",
        0x6040: "t6040",
        0x6041: "t6041",
    }
    if isinstance(chip_id, int) and chip_id in chip_map:
        return chip_map[chip_id]
    joined = " ".join([str(model or ""), *(str(c) for c in (compatible or []))]).lower()
    if any(t in joined for t in ("mac16,13", "mac16,12", "mac16,10", "mac16,1", "j715", "j713", "t8132")):
        return "t8132"
    if any(t in joined for t in ("mac16,7", "mac16,8", "mac16,11", "j614s", "j616s", "t6040")):
        return "t6040"
    if any(t in joined for t in ("mac16,5", "mac16,6", "mac16,9", "j616c", "j614c", "t6041")):
        return "t6041"
    if any(t in joined for t in ("mac14,2", "mac14,15", "mac14,3", "mac14,7", "j413", "j415", "t8112")):
        return "t8112"
    return "unknown"


def find_usbmodem_ports() -> list[str]:
    ports = sorted(glob.glob("/dev/cu.usbmodem*"))
    return [p for p in ports if os.path.exists(p)]


def assert_safe_tty(dev: str) -> str:
    if not dev.startswith("/dev/cu.usbmodem"):
        raise ValueError(f"Refusing non-m1n1 serial device '{dev}' (expected /dev/cu.usbmodem*)")
    if not os.path.exists(dev):
        raise FileNotFoundError(f"Serial device not found: {dev}")
    return dev


def connect_proxy(device: str):
    assert_safe_tty(device)
    if str(M1N1_PROXYCLIENT) not in sys.path:
        sys.path.insert(0, str(M1N1_PROXYCLIENT))
    from m1n1.proxy import M1N1Proxy, UartInterface  # type: ignore
    from m1n1.proxyutils import ProxyUtils  # type: ignore

    assert_no_m1n1_setup()
    iface = UartInterface(device)
    p = M1N1Proxy(iface, debug=False)
    u = ProxyUtils(p)
    assert_no_m1n1_setup()
    return iface, p, u


def cmd_scan(_args: argparse.Namespace) -> int:
    ports = find_usbmodem_ports()
    print(json.dumps({"usbmodem_ports": ports, "count": len(ports)}, indent=2))
    return 0 if ports else 1


def cmd_probe(args: argparse.Namespace) -> int:
    ports = [args.device] if args.device else find_usbmodem_ports()
    if not ports:
        print("ERROR: No /dev/cu.usbmodem* port found. Ensure target Mac is in m1n1 proxy mode and connected to the DFU/Debug USB-C port.", file=sys.stderr)
        return 1
    dev = ports[0]
    iface, p, u = connect_proxy(dev)
    try:
        compat = list(u.adt["/"].compatible)
        model = str(getattr(u.adt["/"], "model", "unknown"))
        target_type = str(getattr(u.adt["/"], "target_type", "unknown"))
        chosen_cid = getattr(u.adt["chosen"], "chip_id", None) if "chosen" in u.adt else None
        chip_id_int = int(chosen_cid) if isinstance(chosen_cid, int) else None
        soc_profile = identify_soc_profile(chip_id=chip_id_int, model=model, compatible=compat)
        cpus = []
        for c in u.adt["cpus"]:
            cpus.append({
                "name": c.name,
                "reg": int(getattr(c, "reg", 0)),
                "state": str(getattr(c, "state", "")),
                "cluster_type": str(getattr(c, "cluster-type", "")),
            })
        ba = u.ba
        info = {
            "serial_device": dev,
            "m1n1_base": hex(u.base),
            "model": model,
            "target_type": target_type,
            "chip_id": hex(chip_id_int) if chip_id_int is not None else None,
            "soc_profile": soc_profile,
            "compatible": compat,
            "bootargs_rev": u.ba_rev,
            "mem_size": int(ba.mem_size),
            "mem_size_gib": round(int(ba.mem_size) / (1024**3), 2),
            "phys_base": hex(int(ba.phys_base)),
            "top_of_kernel_data": hex(int(ba.top_of_kernel_data)),
            "video": {
                "base": hex(int(ba.video.base)),
                "width": int(ba.video.width),
                "height": int(ba.video.height),
                "stride": int(ba.video.stride),
                "depth": int(ba.video.depth),
            },
            "cpu_count": len(cpus),
            "cpus": cpus,
            "current_el": (p.mrs("CurrentEL") >> 2) & 3,
            "midr_el1": hex(p.mrs("MIDR_EL1")),
            "id_aa64mmfr0_el1": hex(p.mrs("ID_AA64MMFR0_EL1")),
        }

        if args.dump_adt:
            out_path = pathlib.Path(args.dump_adt)
            out_path.parent.mkdir(parents=True, exist_ok=True)
            adt_bytes = iface.readmem(int(ba.devtree) - int(ba.virt_base) + int(ba.phys_base), int(ba.devtree_size))
            out_path.write_bytes(adt_bytes)
            info["adt_dump_path"] = str(out_path)
            info["adt_dump_bytes"] = len(adt_bytes)
            info["adt_dump_sha256"] = hashlib.sha256(adt_bytes).hexdigest()

        print(json.dumps(info, indent=2))
        return 0
    finally:
        iface.dev.close()


def cmd_chainload(args: argparse.Namespace) -> int:
    ports = [args.device] if args.device else find_usbmodem_ports()
    if not ports:
        print("ERROR: No /dev/cu.usbmodem* port found.", file=sys.stderr)
        return 1
    macho_path = pathlib.Path(args.macho)
    if not macho_path.is_file():
        print(f"ERROR: Mach-O payload not found: {macho_path}", file=sys.stderr)
        return 2

    dev = ports[0]
    iface, p, u = connect_proxy(dev)
    from m1n1.macho import MachO  # type: ignore
    from m1n1.bootmem import BOOT_BLOBS, find_boot_blobs, copy_boot_blobs  # type: ignore
    from m1n1.utils import align  # type: ignore
    from construct import Array, Int64ul  # type: ignore

    assert_no_m1n1_setup()
    raw = macho_path.read_bytes()
    print(f"Chainloading {macho_path.name} ({len(raw)} bytes, sha256={hashlib.sha256(raw).hexdigest()[:16]}...) into RAM on {dev}")
    macho = MachO(raw)
    image, _ = macho.prepare_image()
    image += b"\x00\x00\x00\x00"
    new_base = u.base
    entry = macho.entry - macho.vmin + new_base

    blobs, image_size = find_boot_blobs(u.adt["chosen"]["memory-map"]._properties, BOOT_BLOBS, align(len(image)))
    bootargs_off = image_size
    bootargs_size = 0x4000
    image_size += bootargs_size

    image_addr = u.malloc(image_size)
    copy_boot_blobs(p, [(name, src, size, image_addr + off) for name, src, size, off in blobs])
    u.compressed_writemem(image_addr, image, True)
    p.dc_cvau(image_addr, len(image))

    mm = u.adt["chosen"]["memory-map"]
    for name, _src, size, off in blobs:
        mm._properties[name] = (new_base + off, size)
        mm._types[name] = (Array(2, Int64ul), False)
    mm.BootArgs = (new_base + bootargs_off, bootargs_size)

    rvbar = entry & ~0xFFF
    if rvbar != u.base:
        for cpu in u.adt["cpus"]:
            if str(getattr(cpu, "state", "")) == "running":
                continue
            addr, _sz = cpu.cpu_impl_reg
            p.write64(addr, rvbar)

    u.push_adt()
    ba_bytes = iface.readmem(u.ba_addr, bootargs_size)
    iface.writemem(image_addr + bootargs_off, ba_bytes)
    p.dc_cvau(image_addr + bootargs_off, bootargs_size)
    print(f"Jumping to chainloaded m1n1 entry={hex(entry)} (base={hex(new_base)})...")
    p.reload(entry, new_base, image_addr, image_size, new_base + bootargs_off)
    iface.dev.close()
    print("Chainload handed over! Wait 2-3s for /dev/cu.usbmodem* to re-enumerate.")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Safe RAM-only USB-C m1n1 proxy runner")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("scan", help="Scan for /dev/cu.usbmodem* m1n1 ports")

    p_probe = sub.add_parser("probe", help="Read live target hardware info & optionally dump ADT")
    p_probe.add_argument("--device", help="Explicit /dev/cu.usbmodem* device")
    p_probe.add_argument("--dump-adt", help="Save raw live Apple Device Tree binary to path")

    p_cl = sub.add_parser("chainload", help="Chainload our unified-m1n1-win Mach-O in RAM")
    p_cl.add_argument("--device", help="Explicit /dev/cu.usbmodem* device")
    p_cl.add_argument("--macho", default=str(UNIFIED_M1N1_MACHO), help="Path to m1n1.macho")

    args = ap.parse_args()
    if args.cmd == "scan":
        return cmd_scan(args)
    if args.cmd == "probe":
        return cmd_probe(args)
    if args.cmd == "chainload":
        return cmd_chainload(args)
    return 2


if __name__ == "__main__":
    sys.exit(main())
