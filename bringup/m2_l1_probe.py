#!/usr/bin/env python3
"""
L1 Read-Only Live Hardware Probe for Apple Silicon over m1n1 USB-C proxy.
Strictly RAM-only: NEVER imports m1n1.setup or m1n1.hw.pmu, NEVER touches disk/NVRAM/PMU.
"""
from __future__ import annotations

import argparse
import glob
import json
import os
import re
import stat
import sys
from pathlib import Path

SOC_NAMES: dict[int, str] = {
    0x8103: "T8103",
    0x8112: "T8112",
    0x6020: "T6020",
    0x6021: "T6021",
    0x8132: "T8132",
    0x6040: "T6040",
    0x6041: "T6041",
}


def derive_probe_prefix(model: str | None, chip_id: int | None = None) -> str:
    """Derive a clean filename prefix (e.g. 'mac16_13', 'mac14_2', 'mac16_5') from live ADT."""
    if model:
        cleaned = re.sub(r"[^a-z0-9]+", "_", str(model).strip().lower()).strip("_")
        if cleaned and cleaned != "none":
            return cleaned
    if isinstance(chip_id, int) and chip_id in SOC_NAMES:
        return SOC_NAMES[chip_id].lower()
    return "apple_silicon"

def _discover_usbmodem_dev(env_var: str, suffix: str, fallback: str) -> str:
    override = os.environ.get(env_var, "").strip()
    if override:
        return override
    matches = sorted(glob.glob(f"/dev/cu.usbmodem*{suffix}"))
    return matches[0] if matches else fallback


M1N1_PROXY = Path("/Volumes/w11-dev/m1n1/asahi-m1n1/proxyclient")
DEFAULT_DEV = _discover_usbmodem_dev("ASIWIN_M1N1_DEV", "1", "/dev/cu.usbmodemASIWIN0001")


def _assert_no_m1n1_setup() -> None:
    assert "m1n1.setup" not in sys.modules, "SAFETY VIOLATION: m1n1.setup must NEVER be imported"
    assert "m1n1.hw.pmu" not in sys.modules, "SAFETY VIOLATION: m1n1.hw.pmu must NEVER be imported"


_assert_no_m1n1_setup()


def assert_safe_tty(device: str) -> str:
    """Allow ONLY /dev/cu.usbmodem* m1n1 proxy TTYs; refuse disks, block devices, and built-in ports."""
    norm = os.path.normpath(device)
    if not norm.startswith("/dev/cu.usbmodem"):
        raise ValueError(
            f"REFUSED unsafe serial device {device!r}: only /dev/cu.usbmodem* m1n1 proxy TTYs are allowed"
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


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="L1 Read-Only Live Hardware Probe over m1n1 USB-C proxy (strictly RAM-only)."
    )
    ap.add_argument(
        "--dev",
        default=DEFAULT_DEV,
        help=f"m1n1 USB-C proxy serial device (/dev/cu.usbmodem*; default: {DEFAULT_DEV})",
    )
    ap.add_argument(
        "--out-dir",
        default="/Volumes/w11-dev/cache",
        help="Output directory for live ADT dump and JSON summary",
    )
    args = ap.parse_args(argv)

    dev = assert_safe_tty(args.dev)
    out_dir = Path(args.out_dir)
    if os.path.normpath(str(out_dir)).startswith("/dev"):
        raise ValueError(f"REFUSED device path for --out-dir: {out_dir}")
    out_dir.mkdir(parents=True, exist_ok=True)

    if str(M1N1_PROXY) not in sys.path:
        sys.path.insert(0, str(M1N1_PROXY))
    from m1n1.adt import load_adt
    from m1n1.proxy import M1N1Proxy, UartInterface
    from m1n1.proxyutils import ProxyUtils
    from m1n1.sysreg import (
        CurrentEL,
        HCR_EL2,
        ICH_VTR_EL2,
        ID_AA64MMFR0_EL1,
        ID_AA64PFR0_EL1,
        MIDR_EL1,
        MPIDR_EL1,
    )

    _assert_no_m1n1_setup()

    iface = UartInterface(device=dev, debug=False)
    p = M1N1Proxy(iface, debug=False)
    u = ProxyUtils(p, heap_size=64 * 1024 * 1024)

    ba = u.ba
    adt_phys = (ba.devtree - ba.virt_base + ba.phys_base) & 0xFFFFFFFFFFFFFFFF
    adt_data = iface.readmem(adt_phys, ba.devtree_size)
    adt = load_adt(adt_data)

    cur_el = (u.mrs(CurrentEL) >> 2) & 3
    midr = u.mrs(MIDR_EL1)
    mpidr = u.mrs(MPIDR_EL1)
    mmfr0 = u.mrs(ID_AA64MMFR0_EL1)
    pfr0 = u.mrs(ID_AA64PFR0_EL1)
    ich_vtr = u.mrs(ICH_VTR_EL2) if cur_el == 2 else 0
    hcr = u.mrs(HCR_EL2) if cur_el == 2 else 0

    tgran4 = (mmfr0 >> 28) & 0xF
    tgran16 = (mmfr0 >> 20) & 0xF
    pa_range = mmfr0 & 0xF
    lr_count = (ich_vtr & 0x1F) + 1 if cur_el == 2 else 0
    seis = (ich_vtr >> 22) & 1 if cur_el == 2 else 0

    chosen = adt["chosen"]
    chip_id = getattr(chosen, "chip_id", None)
    board_id = getattr(chosen, "board_id", None)
    model = getattr(adt, "model", None)
    target = getattr(adt, "target_type", None)

    prefix = derive_probe_prefix(str(model) if model is not None else None, chip_id if isinstance(chip_id, int) else None)
    adt_path = out_dir / f"{prefix}_adt_live.bin"
    adt_path.write_bytes(adt_data)

    cpus = []
    for c in adt["cpus"]:
        cpus.append({
            "name": c.name,
            "reg": getattr(c, "reg", None),
            "cluster_type": getattr(c, "cluster_type", None),
            "state": getattr(c, "state", None),
        })

    info = {
        "device": dev,
        "model": str(model),
        "target_type": str(target),
        "soc_name": SOC_NAMES.get(chip_id, "UNKNOWN") if isinstance(chip_id, int) else "UNKNOWN",
        "chip_id": hex(chip_id) if isinstance(chip_id, int) else str(chip_id),
        "board_id": hex(board_id) if isinstance(board_id, int) else str(board_id),
        "m1n1_base": hex(u.base),
        "adt_base": hex(ba.devtree - ba.virt_base + ba.phys_base),
        "adt_size": len(adt_data),
        "adt_dump_path": str(adt_path),
        "dram_base": hex(ba.phys_base),
        "dram_size": ba.mem_size,
        "dram_size_gib": round(ba.mem_size / (1024**3), 2),
        "fb": {
            "base": hex(ba.video.base),
            "width": ba.video.width,
            "height": ba.video.height,
            "stride": ba.video.stride,
            "depth": ba.video.depth,
        },
        "regs": {
            "CurrentEL": cur_el,
            "MIDR_EL1": hex(midr),
            "MPIDR_EL1": hex(mpidr),
            "ID_AA64MMFR0_EL1": hex(mmfr0),
            "TGran4_raw": tgran4,
            "TGran4_supported": (tgran4 == 0 or tgran4 == 1),
            "TGran16_raw": tgran16,
            "PARange": pa_range,
            "ID_AA64PFR0_EL1": hex(pfr0),
            "ICH_VTR_EL2": hex(ich_vtr),
            "ICH_LR_count": lr_count,
            "ICH_SEIS": seis,
            "HCR_EL2": hex(hcr),
        },
        "cpu_count": len(cpus),
        "cpus": cpus,
    }

    summary_path = out_dir / f"{prefix}_l1_probe.json"
    summary_path.write_text(json.dumps(info, indent=2))
    print(json.dumps(info, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
