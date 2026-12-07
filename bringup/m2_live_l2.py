#!/usr/bin/env python3
"""
Live RAM-only USB-C loader for Apple Silicon M2 Air (Mac14,2 / T8112) over m1n1 proxy.
STRICT SAFETY: NEVER imports m1n1.setup or m1n1.hw.pmu; NEVER writes disk/NVRAM/PMU.

Subcommands:
  chainload   : Chainload our unified-m1n1-win/build/m1n1.macho into M2 RAM
  boot-uefi   : Initialize hv_win (vGICv3 + PSCI + VMID1 + HVC console) and boot
                ASI_WIN_EFI-t8112-hvc.fd (optionally with winram.img!) in M2 RAM
"""
from __future__ import annotations

import argparse
import datetime as dt
import glob
import os
import stat
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path
from typing import Any

M1N1_PROXY = Path("/Volumes/w11-dev/m1n1/asahi-m1n1/proxyclient")


def _assert_no_m1n1_setup() -> None:
    assert "m1n1.setup" not in sys.modules, "SAFETY: m1n1.setup banned"
    assert "m1n1.hw.pmu" not in sys.modules, "SAFETY: m1n1.hw.pmu banned"


_assert_no_m1n1_setup()


def _import_m1n1() -> dict[str, Any]:
    """Lazily import safe m1n1 proxyclient modules (NEVER m1n1.setup or m1n1.hw.pmu)."""
    if str(M1N1_PROXY) not in sys.path:
        sys.path.insert(0, str(M1N1_PROXY))
    from construct import Array, Int64ul
    from m1n1.adt import load_adt
    from m1n1.bootmem import BOOT_BLOBS, copy_boot_blobs, find_boot_blobs
    from m1n1.macho import MachO
    from m1n1.proxy import EXC, START, M1N1Proxy, UartInterface
    from m1n1.proxyutils import ProxyUtils
    from m1n1.sysreg import (
        CNTP_CTL_EL02,
        CNTV_CTL_EL02,
        CNTVOFF_EL2,
        CPACR_EL12,
        MAIR_EL12,
        SCTLR_EL12,
        TCR_EL12,
        TTBR0_EL12,
        TTBR1_EL12,
        VBAR_EL12,
    )
    from m1n1.tgtypes import BootArgs_r1, BootArgs_r2, BootArgs_r3
    from m1n1.utils import align

    _assert_no_m1n1_setup()
    return {
        "Array": Array,
        "Int64ul": Int64ul,
        "load_adt": load_adt,
        "BOOT_BLOBS": BOOT_BLOBS,
        "copy_boot_blobs": copy_boot_blobs,
        "find_boot_blobs": find_boot_blobs,
        "MachO": MachO,
        "EXC": EXC,
        "START": START,
        "M1N1Proxy": M1N1Proxy,
        "UartInterface": UartInterface,
        "ProxyUtils": ProxyUtils,
        "CNTP_CTL_EL02": CNTP_CTL_EL02,
        "CNTV_CTL_EL02": CNTV_CTL_EL02,
        "CNTVOFF_EL2": CNTVOFF_EL2,
        "CPACR_EL12": CPACR_EL12,
        "MAIR_EL12": MAIR_EL12,
        "SCTLR_EL12": SCTLR_EL12,
        "TCR_EL12": TCR_EL12,
        "TTBR0_EL12": TTBR0_EL12,
        "TTBR1_EL12": TTBR1_EL12,
        "VBAR_EL12": VBAR_EL12,
        "BootArgs_r1": BootArgs_r1,
        "BootArgs_r2": BootArgs_r2,
        "BootArgs_r3": BootArgs_r3,
        "align": align,
    }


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


def sanitize_serial_number(raw: Any, max_len: int = 64) -> str | None:
    """Sanitize a raw ADT/CLI serial number into safe printable ASCII (or None if empty/invalid)."""
    if raw is None:
        return None
    if isinstance(raw, (list, tuple)):
        if not raw:
            return None
        raw = raw[0]
        if raw is None:
            return None
    if isinstance(raw, (bytes, bytearray, memoryview)):
        raw_bytes = bytes(raw).split(b"\x00", 1)[0]
        text = raw_bytes.decode("ascii", errors="ignore")
    elif isinstance(raw, str):
        text = raw.split("\x00", 1)[0]
    else:
        return None

    # Keep only printable ASCII characters (0x20..0x7E) and strip surrounding whitespace
    cleaned = "".join(ch for ch in text if 0x20 <= ord(ch) <= 0x7E).strip()
    if not cleaned:
        return None
    return cleaned[:max_len]


def escape_dts_string(value: str) -> str:
    """Escape a string literal for safe inclusion inside double-quoted DTS property syntax."""
    safe = value.replace("\x00", "").replace("\r", "").replace("\n", "")
    return safe.replace("\\", "\\\\").replace('"', '\\"')


def extract_adt_serial_number(adt: Any) -> str | None:
    """Safely extract and sanitize `/serial-number` from a live m1n1 ADT (never raises)."""
    if adt is None:
        return None

    candidates: list[Any] = []
    # 1. Try root node via adt["/"] (standard m1n1 ADTNode access)
    try:
        root = adt["/"]
        if root is not None:
            candidates.append(root)
    except Exception:
        pass
    # 2. Fall back to adt itself (in case caller passed the root node or a flat dict)
    candidates.append(adt)

    for node in candidates:
        # Check dict-like `_properties` mapping first (m1n1 ADTNode internal store)
        try:
            props = getattr(node, "_properties", None)
            if isinstance(props, dict):
                for key in ("serial-number", "serial_number"):
                    if key in props:
                        cleaned = sanitize_serial_number(props[key])
                        if cleaned:
                            return cleaned
        except Exception:
            pass

        # Check mapping lookup (dict / custom __getitem__)
        for key in ("serial-number", "serial_number", "/serial-number"):
            try:
                if hasattr(node, "get") and callable(node.get):
                    val = node.get(key)
                else:
                    val = node[key]
                cleaned = sanitize_serial_number(val)
                if cleaned:
                    return cleaned
            except Exception:
                pass

        # Check Python attribute access (m1n1 ADTNode exposes `serial-number` as `.serial_number`)
        for attr in ("serial_number", "serial-number"):
            try:
                val = getattr(node, attr, None)
                cleaned = sanitize_serial_number(val)
                if cleaned:
                    return cleaned
            except Exception:
                pass

    return None

P_HEAPBLOCK_SET_LIMIT = 0x604  # Verified in m1n1/proxy.py:626 & src/proxy.h:102 / src/proxy.c:410
P_HV_WIN_INIT = 0xC14
P_HV_WIN_FB_SHADOW = 0xC15
P_HV_WIN_MTP_FW = 0xC16
P_HV_MAP = 0xC02
P_HV_START = 0xC03
P_HV_INIT = 0xC00

HV_WIN_FLAG_VTPM = 1 << 5       # 0x0020 (vTPM 2.0 CRB)
HV_WIN_FLAG_TSO = 1 << 6        # 0x0040 (Apple HW TSO)
HV_WIN_FLAG_AGX_WDDM = 1 << 12  # 0x1000 (Phase-2 M2 G14G WDDM handoff + AGBP 1 GiB)
HV_WIN_FLAG_MEDIA = 1 << 22     # 0x400000 (Opt-in MED0 AVD0/AVE0/AJP0 + DARTs + SPI 719..721)
HV_WIN_FLAG_ANE = 1 << 23       # 0x800000 (Opt-in ANE0 Apple Neural Engine + DART + SPI 722)

MIB = 1024 * 1024
GIB = 1024 * MIB
AGX_WDDM_MIN_GUEST_RAM = 2 * GIB  # 1 GiB AGBP pool + UEFI/Windows headroom
GUEST_RAM_BASE_DEFAULT = 0x810000000
GUEST_RAM_ALIGN = 32 * MIB


def align_up(value: int, alignment: int) -> int:
    return (int(value) + alignment - 1) & ~(alignment - 1)


def align_down(value: int, alignment: int) -> int:
    return int(value) & ~(alignment - 1)


def compute_dynamic_ram_layout(
    *,
    phys_base: int,
    mem_size: int,
    heap_top: int,
    fb_width: int,
    fb_height: int,
    fb_stride: int,
    hw_fb_base: int,
    fb_depth: int,
    ram_gb: str | int | float,
    direct_fb: bool = False,
    winram_size: int | None = None,
    mtp_fw_size: int = 0,
) -> dict[str, Any]:
    """Compute dynamic guest RAM, shadow FB, RAM-disk, and MTP firmware layout from live boot_args.

    Adapts automatically to 8 / 16 / 24 GiB M2 Air (13" J413 & 15" J415 panels) and guarantees:
      - guest_ram_base >= align_up(heap_top + 32 MiB, 32 MiB) (default 0x810000000)
      - fb_size = align_up(fb_stride * fb_height, 0x10000)
      - shadow_fb_base aligned down to 32 MiB below ram_end with headroom for FB + MTP FW
      - fw_addr = align_up(shadow_fb_base + fb_size, 0x100000), strictly below ram_end
      - --ram-gb accepts 'max' or integer/float GiB aligned down to 32 MiB
    """
    ram_end = int(phys_base) + int(mem_size)
    fb_size = align_up(int(fb_stride) * int(fb_height), 0x10000)
    use_shadow_fb = ((int(fb_depth) & 0xFF) == 30) and not direct_fb

    fw_need = align_up(max(int(mtp_fw_size), 1 * MIB), 1 * MIB)
    top_reserve = max(24 * MIB, fb_size + max(8 * MIB, fw_need))
    shadow_fb_base = align_down(ram_end - top_reserve, GUEST_RAM_ALIGN)
    fw_addr = align_up(shadow_fb_base + fb_size, 1 * MIB)
    while fw_addr + fw_need > ram_end:
        shadow_fb_base -= GUEST_RAM_ALIGN
        fw_addr = align_up(shadow_fb_base + fb_size, 1 * MIB)

    fb_base = shadow_fb_base if use_shadow_fb else int(hw_fb_base)
    ceiling_pa = shadow_fb_base

    min_guest_ram_base = align_up(int(heap_top) + 32 * MIB, GUEST_RAM_ALIGN)
    guest_ram_base = max(GUEST_RAM_BASE_DEFAULT, min_guest_ram_base)
    if guest_ram_base < min_guest_ram_base:
        raise ValueError(
            f"guest_ram_base 0x{guest_ram_base:x} below safe heap guard 0x{min_guest_ram_base:x}"
        )
    if guest_ram_base >= ceiling_pa:
        raise ValueError(
            f"guest_ram_base 0x{guest_ram_base:x} exceeds dynamic DRAM ceiling 0x{ceiling_pa:x}"
        )

    ramdisk_total: int | None = None
    if winram_size is not None:
        ramdisk_total = align_up(int(winram_size) + 4096, 1 * MIB)

    avail_for_guest = ceiling_pa - guest_ram_base - (ramdisk_total or 0)
    max_guest_ram_size = align_down(avail_for_guest, GUEST_RAM_ALIGN)
    if max_guest_ram_size <= 0:
        raise ValueError(
            f"Insufficient DRAM between 0x{guest_ram_base:x} and ceiling 0x{ceiling_pa:x} "
            f"(ramdisk_total={ramdisk_total or 0})"
        )

    ram_spec = str(ram_gb).strip().lower()
    if ram_spec == "max":
        guest_ram_size = max_guest_ram_size
    else:
        try:
            gb_val = float(ram_spec)
        except ValueError as exc:
            raise ValueError(f"Invalid --ram-gb value {ram_gb!r}: expected 'max' or a positive number") from exc
        if gb_val <= 0:
            raise ValueError(f"--ram-gb must be positive, got {ram_gb!r}")
        guest_ram_size = align_down(int(round(gb_val * GIB)), GUEST_RAM_ALIGN)
        if guest_ram_size <= 0:
            raise ValueError(f"--ram-gb {ram_gb!r} is smaller than 32 MiB alignment")
        if guest_ram_size > max_guest_ram_size:
            raise ValueError(
                f"--ram-gb {ram_gb} ({guest_ram_size // MIB} MiB) exceeds safe dynamic DRAM ceiling "
                f"0x{ceiling_pa:x} (max {max_guest_ram_size / GIB:.4f} GiB = {max_guest_ram_size // MIB} MiB)"
            )

    ramdisk_base = (guest_ram_base + guest_ram_size) if ramdisk_total is not None else None
    if ramdisk_base is not None and ramdisk_base + ramdisk_total > ceiling_pa:
        raise ValueError(
            f"guest RAM ({guest_ram_size // MIB} MiB) + winram ({ramdisk_total // MIB} MiB) "
            f"exceeds dynamic ceiling 0x{ceiling_pa:x}"
        )

    return {
        "ram_end": ram_end,
        "min_guest_ram_base": min_guest_ram_base,
        "guest_ram_base": guest_ram_base,
        "guest_ram_size": guest_ram_size,
        "max_guest_ram_size": max_guest_ram_size,
        "ceiling_pa": ceiling_pa,
        "use_shadow_fb": use_shadow_fb,
        "shadow_fb_base": shadow_fb_base,
        "fb_base": fb_base,
        "hw_fb_base": int(hw_fb_base),
        "fb_width": int(fb_width),
        "fb_height": int(fb_height),
        "fb_stride": int(fb_stride),
        "fb_size": fb_size,
        "fw_addr": fw_addr,
        "ramdisk_base": ramdisk_base,
        "ramdisk_total": ramdisk_total,
    }

def _discover_usbmodem_dev(env_var: str, suffix: str, fallback: str) -> str:
    override = os.environ.get(env_var, "").strip()
    if override:
        return override
    matches = sorted(glob.glob(f"/dev/cu.usbmodem*{suffix}"))
    return matches[0] if matches else fallback


DEFAULT_DEV = _discover_usbmodem_dev("ASIWIN_M1N1_DEV", "1", "/dev/cu.usbmodemASIWIN0001")
DEFAULT_MACHO = Path("/Volumes/w11-dev/m1n1/unified-m1n1-win/build/m1n1.macho")
DEFAULT_EFI = Path("/Volumes/w11-dev/edk2/out/ASI_WIN_EFI-t8112-hvc.fd")
DEFAULT_MTP_FW = Path("/Volumes/w11-dev/images/firmware-pack/j413-vendorfw/tpmtfw-j413.bin")
DEFAULT_WINRAM = Path("/Volumes/w11-dev/images/winram.img")
DTC = Path("/opt/homebrew/bin/dtc")


def _drain_serial(iface: Any, settle_s: float = 0.05) -> None:
    """Drain any stale unread USB CDC reply bytes so proxy commands stay in lockstep."""
    dev = getattr(iface, "dev", None)
    if dev is None:
        return
    try:
        if hasattr(dev, "reset_input_buffer"):
            dev.reset_input_buffer()
        time.sleep(settle_s)
        while getattr(dev, "in_waiting", 0) > 0:
            dev.read(dev.in_waiting)
            time.sleep(0.02)
    except Exception:
        pass


def open_proxy(dev: str, heap_size: int = 64 * 1024 * 1024, m1n1_heap: int = 128 * 1024 * 1024):
    safe_dev = assert_safe_tty(dev)
    m = _import_m1n1()
    iface = m["UartInterface"](device=safe_dev, debug=False)
    _drain_serial(iface)
    for _ in range(4):
        try:
            iface.nop()
            time.sleep(0.03)
            if getattr(iface.dev, "in_waiting", 0) > 0:
                _drain_serial(iface)
                iface.nop()
            break
        except Exception:
            _drain_serial(iface, settle_s=0.1)
    else:
        _drain_serial(iface)
        iface.nop()
    p = m["M1N1Proxy"](iface, debug=False)
    u = m["ProxyUtils"](p, heap_size=heap_size, m1n1_heap=m1n1_heap)
    return iface, p, u


def cmd_exit_guest(args: argparse.Namespace) -> int:
    safe_dev = assert_safe_tty(args.dev)
    m = _import_m1n1()
    iface = m["UartInterface"](device=safe_dev, debug=False)
    iface.dev.timeout = 2.0
    _drain_serial(iface)
    iface.nop()
    p = m["M1N1Proxy"](iface, debug=False)
    print("[L2] Sending EXC_EXIT_GUEST (3) to return to top-level m1n1 proxy...")
    try:
        p.exit(3)
    except Exception as exc:
        print(f"[L2] exit note: {exc}")
    time.sleep(0.5)
    for _ in range(4):
        _drain_serial(iface, settle_s=0.05)
        try:
            iface.nop()
            time.sleep(0.05)
            _drain_serial(iface, settle_s=0.02)
            print("[L2] Back in top-level m1n1 proxy!")
            return 0
        except Exception:
            time.sleep(0.15)
    _drain_serial(iface)
    iface.nop()
    return 0


def assemble_relocator(entry: int, base_addr: int) -> bytes:
    """Assemble the 9-instruction ARM64 m1n1 relocator stub using aarch64-elf-as/ld/objcopy."""
    src = f"""
.global _start
_start:
1:
    ldp x4, x5, [x1], #16
    stp x4, x5, [x2]
    dc cvau, x2
    ic ivau, x2
    add x2, x2, #16
    sub x3, x3, #16
    cbnz x3, 1b
    ldr x1, ={entry:#x}
    br x1
"""
    with tempfile.TemporaryDirectory() as td:
        td_p = Path(td)
        s_f = td_p / "stub.S"
        o_f = td_p / "stub.o"
        elf_f = td_p / "stub.elf"
        bin_f = td_p / "stub.bin"
        s_f.write_text(src)
        subprocess.run(["/opt/homebrew/bin/aarch64-elf-as", "-o", str(o_f), str(s_f)], check=True)
        subprocess.run(
            ["/opt/homebrew/bin/aarch64-elf-ld", "-Ttext", f"{base_addr:#x}", "-o", str(elf_f), str(o_f)],
            check=True,
        )
        subprocess.run(["/opt/homebrew/bin/aarch64-elf-objcopy", "-O", "binary", str(elf_f), str(bin_f)], check=True)
        return bin_f.read_bytes()


def cmd_chainload(args: argparse.Namespace) -> int:
    m = _import_m1n1()
    Array = m["Array"]
    Int64ul = m["Int64ul"]
    load_adt = m["load_adt"]
    BOOT_BLOBS = m["BOOT_BLOBS"]
    copy_boot_blobs = m["copy_boot_blobs"]
    find_boot_blobs = m["find_boot_blobs"]
    MachO = m["MachO"]
    BootArgs_r1 = m["BootArgs_r1"]
    BootArgs_r2 = m["BootArgs_r2"]
    BootArgs_r3 = m["BootArgs_r3"]
    align = m["align"]

    macho_path = Path(args.macho)
    print(f"[L2a] Opening m1n1 proxy on {args.dev}...")
    iface, p, u = open_proxy(args.dev)

    new_base = u.base
    raw = macho_path.read_bytes()
    macho = MachO(raw)
    image, _ = macho.prepare_image()
    image += b"\x00\x00\x00\x00"
    entry = macho.entry - macho.vmin + new_base

    # Read live ADT using proper 64-bit unsigned arithmetic (handles iBoot ASLR negative-wrapped virt_base)
    ba = u.ba
    adt_phys = (ba.devtree - ba.virt_base + ba.phys_base) & 0xFFFFFFFFFFFFFFFF
    adt_data = iface.readmem(adt_phys, ba.devtree_size)
    u.adt = load_adt(adt_data)

    blobs, image_size = find_boot_blobs(
        u.adt["chosen"]["memory-map"]._properties, BOOT_BLOBS, align(len(image))
    )
    bootargs_off = image_size
    bootargs_size = 0x4000
    image_size += bootargs_size

    # Allocate & assemble relocator stub BEFORE mutating ADT in RAM
    image_addr = u.malloc(image_size + 0x1000)
    stub_addr = image_addr + image_size
    stub_bytes = assemble_relocator(entry, stub_addr)

    print(f"[L2a] Chainloading {macho_path.name} ({len(image)} B, total region 0x{image_size:x}, stub {len(stub_bytes)} B)...")
    copy_boot_blobs(p, [(name, src, size, image_addr + off) for name, src, size, off in blobs])
    u.compressed_writemem(image_addr, image, True)
    p.dc_cvau(image_addr, len(image))

    for name, src, size, off in blobs:
        mm = u.adt["chosen"]["memory-map"]
        mm._properties[name] = (new_base + off, size)
        mm._types[name] = (Array(2, Int64ul), False)
    u.adt["chosen"]["memory-map"].BootArgs = (new_base + bootargs_off, bootargs_size)

    new_adt = u.adt.build()
    assert len(new_adt) <= ba.devtree_size, f"ADT grew too large: {len(new_adt)} > {ba.devtree_size}"
    iface.writemem(adt_phys, new_adt)
    p.dc_cvau(adt_phys, len(new_adt))

    tba = ba.copy()
    tba.top_of_kernel_data = new_base + image_size
    if tba.revision <= 1:
        ba_bytes = BootArgs_r1.build(tba)
    elif tba.revision == 2:
        ba_bytes = BootArgs_r2.build(tba)
    else:
        ba_bytes = BootArgs_r3.build(tba)
    iface.writemem(image_addr + bootargs_off, ba_bytes)

    iface.writemem(stub_addr, stub_bytes)
    p.dc_cvau(stub_addr, len(stub_bytes))
    p.ic_ivau(stub_addr, len(stub_bytes))

    print(f"[L2a] Reloading into unified-m1n1-win (entry=0x{entry:x})...")
    p.reload(stub_addr, new_base + bootargs_off, image_addr, new_base, image_size)
    iface.nop()
    print("[L2a] SUCCESS: unified-m1n1-win is LIVE and responding on USB-C proxy!")
    return 0


def render_guest_dts(
    guest_ram_base: int,
    guest_ram_size: int,
    fb_base: int,
    fb_w: int,
    fb_h: int,
    fb_stride: int,
    ramdisk_base: int | None = None,
    ramdisk_size: int | None = None,
    enable_ans_uefi: bool = False,
    enable_tpm: bool = False,
    serial_number: str | None = None,
) -> str:
    """Render clean FDT source (DTS) for AsiWinPkg (T8112 8 cores, vGICv3 @ 0xF00000000/0xF10000000)."""
    cpu_nodes = []
    # Real Mac14,2 T8112 hardware MPIDR_EL1 values: E=0..3 (Aff2=0,Aff1=0), P=0x10100..0x10103 (Aff2=1,Aff1=1)
    mpidrs = [0x0, 0x1, 0x2, 0x3, 0x10100, 0x10101, 0x10102, 0x10103]
    for idx, mpidr in enumerate(mpidrs):
        cpu_nodes.append(
            f"""        cpu@{mpidr:x} {{
            device_type = "cpu";
            compatible = "arm,armv8";
            reg = <0x0 0x{mpidr:x}>;
            enable-method = "psci";
        }};"""
        )

    resmem = ""
    if ramdisk_base is not None and ramdisk_size is not None:
        resmem = f"""
    reserved-memory {{
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        ramdisk@{ramdisk_base:x} {{
            compatible = "asi,ramdisk", "watari,ramdisk";
            reg = <0x{(ramdisk_base >> 32):x} 0x{(ramdisk_base & 0xFFFFFFFF):x} 0x{(ramdisk_size >> 32):x} 0x{(ramdisk_size & 0xFFFFFFFF):x}>;
            no-map;
        }};
    }};"""

    ans_node = ""
    if enable_ans_uefi:
        ans_node = """
    ans@27bcc0000 {
        compatible = "apple,t8112-ans2", "apple,nvme-ans2";
        reg = <0x2 0x7bcc0000 0x0 0x60000>,
              <0x2 0x77400000 0x0 0x6c000>;
    };"""

    tpm_node = ""
    if enable_tpm:
        tpm_node = """
    tpm@f4000000 {
        compatible = "asi,vtpm-crb", "tcg,tpm-crb", "microsoft,tpm-crb", "tcg,tpm-tis-mmio";
        reg = <0x0 0xf4000000 0x0 0x00005000>;
    };"""

    clean_serial = sanitize_serial_number(serial_number)
    serial_prop = (
        f'\n    serial-number = "{escape_dts_string(clean_serial)}";'
        if clean_serial
        else ""
    )

    return f"""/dts-v1/;

/ {{
    model = "Apple MacBook Air (M2, J413, AsiWin EL2)";
    compatible = "apple,j413", "apple,t8112", "linux,dummy-virt";{serial_prop}
    #address-cells = <2>;
    #size-cells = <2>;
    interrupt-parent = <&gic>;

    chosen {{
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        bootargs = "asiwin.soc=t8112";
        framebuffer@{fb_base:x} {{
            compatible = "simple-framebuffer";
            reg = <0x{(fb_base >> 32):x} 0x{(fb_base & 0xFFFFFFFF):x} 0x0 0x{(fb_stride * fb_h):x}>;
            width = <{fb_w}>;
            height = <{fb_h}>;
            stride = <{fb_stride}>;
            format = "x8r8g8b8";
        }};
    }};

    memory@{guest_ram_base:x} {{
        device_type = "memory";
        reg = <0x{(guest_ram_base >> 32):x} 0x{(guest_ram_base & 0xFFFFFFFF):x} 0x{(guest_ram_size >> 32):x} 0x{(guest_ram_size & 0xFFFFFFFF):x}>;
    }};
{resmem}
    cpus {{
        #address-cells = <2>;
        #size-cells = <0>;
{chr(10).join(cpu_nodes)}
    }};

    psci {{
        compatible = "arm,psci-1.0", "arm,psci-0.2";
        method = "hvc";
    }};

    gic: intc@f0000000 {{
        compatible = "arm,gic-v3";
        #interrupt-cells = <3>;
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        interrupt-controller;
        reg = <0x0 0xf0000000 0x0 0x00010000>,
              <0x0 0xf1000000 0x0 0x00100000>;
    }};

    timer {{
        compatible = "arm,armv8-timer";
        interrupts = <1 13 0x4>,
                     <1 14 0x4>,
                     <1 11 0x4>,
                     <1 10 0x4>;
        always-on;
    }};{ans_node}{tpm_node}
}};
"""


def build_guest_dtb(
    guest_ram_base: int,
    guest_ram_size: int,
    fb_base: int,
    fb_w: int,
    fb_h: int,
    fb_stride: int,
    ramdisk_base: int | None = None,
    ramdisk_size: int | None = None,
    enable_ans_uefi: bool = False,
    enable_tpm: bool = False,
    serial_number: str | None = None,
) -> bytes:
    """Build a clean FDT for AsiWinPkg (T8112 8 cores, vGICv3 @ 0xF00000000/0xF10000000)."""
    dts = render_guest_dts(
        guest_ram_base,
        guest_ram_size,
        fb_base,
        fb_w,
        fb_h,
        fb_stride,
        ramdisk_base=ramdisk_base,
        ramdisk_size=ramdisk_size,
        enable_ans_uefi=enable_ans_uefi,
        enable_tpm=enable_tpm,
        serial_number=serial_number,
    )
    with tempfile.TemporaryDirectory() as td:
        dts_f = Path(td) / "guest.dts"
        dtb_f = Path(td) / "guest.dtb"
        dts_f.write_text(dts, encoding="utf-8")
        subprocess.run([str(DTC), "-I", "dts", "-O", "dtb", "-o", str(dtb_f), str(dts_f)], check=True)
        return dtb_f.read_bytes()


def build_wramdsk1_trailer(img_bytes: bytes) -> bytes:
    crc = zlib.crc32(img_bytes) & 0xFFFFFFFF
    trailer = bytearray(4096)
    trailer[0:8] = b"WRAMDSK1"
    struct.pack_into("<QI", trailer, 8, len(img_bytes), crc)
    return bytes(trailer)


def cmd_boot_uefi(args: argparse.Namespace) -> int:
    m = _import_m1n1()
    load_adt = m["load_adt"]
    align = m["align"]
    EXC = m["EXC"]
    START = m["START"]
    CNTP_CTL_EL02 = m["CNTP_CTL_EL02"]
    CNTV_CTL_EL02 = m["CNTV_CTL_EL02"]
    CNTVOFF_EL2 = m["CNTVOFF_EL2"]
    CPACR_EL12 = m["CPACR_EL12"]
    MAIR_EL12 = m["MAIR_EL12"]
    SCTLR_EL12 = m["SCTLR_EL12"]
    TCR_EL12 = m["TCR_EL12"]
    TTBR0_EL12 = m["TTBR0_EL12"]
    TTBR1_EL12 = m["TTBR1_EL12"]
    VBAR_EL12 = m["VBAR_EL12"]

    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_dir = Path("/Volumes/w11-dev/runs") / f"m2-live-{args.label}-{stamp}"
    run_dir.mkdir(parents=True, exist_ok=True)
    log_path = run_dir / "uart.log"

    efi_bytes = Path(args.efi).read_bytes()
    assert efi_bytes[0x38:0x3C] == b"ARM\x64", "Invalid ARM64 Image header in UEFI FD"

    print(f"[L2b] Connecting to unified-m1n1-win on {args.dev}...")
    iface, p, u = open_proxy(args.dev, heap_size=32 * MIB, m1n1_heap=64 * MIB)
    ba = u.ba
    hw_fb_base = ba.video.base
    fb_w, fb_h, fb_stride = ba.video.width, ba.video.height, ba.video.stride

    wr_path = Path(args.winram) if args.winram else None
    wr_size = wr_path.stat().st_size if wr_path else None
    mtp_fw_path = Path(args.mtp_fw) if args.mtp_fw else None
    mtp_fw_size = mtp_fw_path.stat().st_size if (mtp_fw_path and mtp_fw_path.exists()) else 0

    try:
        layout = compute_dynamic_ram_layout(
            phys_base=ba.phys_base,
            mem_size=ba.mem_size,
            heap_top=u.heap_top,
            fb_width=fb_w,
            fb_height=fb_h,
            fb_stride=fb_stride,
            hw_fb_base=hw_fb_base,
            fb_depth=ba.video.depth,
            ram_gb=args.ram_gb,
            direct_fb=args.direct_fb,
            winram_size=wr_size,
            mtp_fw_size=mtp_fw_size,
        )
    except ValueError as exc:
        print(f"[L2b] ERROR: {exc}")
        return 1

    ram_end = layout["ram_end"]
    fb_size = layout["fb_size"]
    use_shadow_fb = layout["use_shadow_fb"]
    fb_base = layout["fb_base"]
    fw_addr = layout["fw_addr"]
    guest_ram_base = layout["guest_ram_base"]
    guest_ram_size = layout["guest_ram_size"]
    ceiling_pa = layout["ceiling_pa"]
    ramdisk_base = layout["ramdisk_base"]
    ramdisk_total = layout["ramdisk_total"]

    assert guest_ram_base >= layout["min_guest_ram_base"], (
        f"guest_ram_base 0x{guest_ram_base:x} < align(heap_top+32MiB) 0x{layout['min_guest_ram_base']:x}"
    )
    print(
        f"[L2b] Dynamic RAM map: ram_end=0x{ram_end:x}, heap_top=0x{u.heap_top:x}, "
        f"guest_ram=0x{guest_ram_base:x}+0x{guest_ram_size:x} "
        f"({guest_ram_size / GIB:.4f} GiB / {guest_ram_size // MIB} MiB), "
        f"fb=0x{fb_base:x}+0x{fb_size:x} ({fb_w}x{fb_h}), fw_addr=0x{fw_addr:x}"
    )
    # Lock m1n1's C heapblock allocator strictly below guest_ram_base (P_HEAPBLOCK_SET_LIMIT = 0x604)
    p.request(P_HEAPBLOCK_SET_LIMIT, guest_ram_base)
    print(f"[L2b] P_HEAPBLOCK_SET_LIMIT (0x{P_HEAPBLOCK_SET_LIMIT:x}) set to 0x{guest_ram_base:x}")

    efi_load_addr = guest_ram_base + 0x00200000  # 2 MiB aligned
    dtb_load_addr = guest_ram_base + 0x01000000  # 16 MiB offset

    if wr_path is not None and ramdisk_base is not None and ramdisk_total is not None:
        trailer_addr = ramdisk_base + ramdisk_total - 4096
        already_loaded = False
        if args.reuse_winram:
            try:
                existing = iface.readmem(trailer_addr, 20)
                if existing[:8] == b"WRAMDSK1":
                    ex_size, ex_crc = struct.unpack_from("<QI", existing, 8)
                    if ex_size == wr_size:
                        already_loaded = True
                        print(f"[L3] Reusing winram.img already in M2 RAM @ 0x{ramdisk_base:x} ({wr_size // (1024*1024)} MiB, crc=0x{ex_crc:08x})!")
            except Exception:
                pass
        if not already_loaded:
            wr_data = wr_path.read_bytes()
            trailer = build_wramdsk1_trailer(wr_data)
            print(f"[L3] Uploading winram.img ({len(wr_data) // (1024*1024)} MiB) raw to 0x{ramdisk_base:x}...")
            prev_timeout = iface.dev.timeout
            iface.dev.timeout = 15.0
            # Use 256 KiB USB CDC slices to avoid macOS 27 CDC buffer stalls on 2 MiB writes
            slice_sz = 256 * 1024
            t0 = time.monotonic()
            for off in range(0, len(wr_data), slice_sz):
                chunk = wr_data[off : off + slice_sz]
                iface.writemem(ramdisk_base + off, chunk, False)
                if ((off // slice_sz) + 1) % 256 == 0 or off + len(chunk) == len(wr_data):
                    done_mb = (off + len(chunk)) / (1024 * 1024)
                    print(f"  uploaded {done_mb:.1f} / {len(wr_data)/(1024*1024):.1f} MiB ({done_mb / max(0.01, time.monotonic() - t0):.1f} MiB/s)", flush=True)
            iface.writemem(trailer_addr, trailer, False)
            iface.dev.timeout = prev_timeout
            p.dc_cvau(ramdisk_base, ramdisk_total)
            print(f"[L3] WRAMDSK1 trailer written @ 0x{trailer_addr:x}")

    hv_flags = resolve_hv_win_flags(args)
    if (hv_flags & HV_WIN_FLAG_AGX_WDDM) and guest_ram_size < AGX_WDDM_MIN_GUEST_RAM:
        print(
            f"[L2b] ERROR: --agx-wddm (HV_WIN_FLAG_AGX_WDDM=0x{HV_WIN_FLAG_AGX_WDDM:x}) requires at least "
            f"{AGX_WDDM_MIN_GUEST_RAM // GIB} GiB guest RAM for the 1 GiB AGBP backing pool + OS headroom "
            f"(got {guest_ram_size / GIB:.2f} GiB)"
        )
        return 1
    enable_ans_uefi = bool((hv_flags & 4) and (not args.winram or args.ans_uefi))
    enable_tpm = bool(hv_flags & HV_WIN_FLAG_VTPM)
    if enable_ans_uefi:
        print("[L4] Exposing internal Apple ANS2 NVMe node in FDT for UEFI AppleAnsDxe permanent disk boot")
    if enable_tpm:
        print("[L4] Enabling EL2 vTPM 2.0 CRB (flags|=0x20) & injecting tpm@f4000000 FDT node for EDK2 TPM0/TPM2")
    if hv_flags & HV_WIN_FLAG_TSO:
        print("[L4] Enabling optional Apple Hardware TSO mode (flags|=0x40)")
    if hv_flags & HV_WIN_FLAG_AGX_WDDM:
        print(
            f"[L4] Enabling Phase-2 T8112/G14G AGX WDDM handoff (flags|=0x{HV_WIN_FLAG_AGX_WDDM:x}: "
            "EL2 UAT/HwData/PS_GFX + UEFI AGBP 1 GiB pool + ACPI APG08112 SSDT)"
        )
    if hv_flags & HV_WIN_FLAG_MEDIA:
        print(
            f"[L4] Enabling opt-in Hardware Media MED0 (flags|=0x{HV_WIN_FLAG_MEDIA:x}: "
            "AVD0/AVE0/AJP0/1 + DARTs + SPI 719..721)"
        )
    if hv_flags & HV_WIN_FLAG_ANE:
        print(
            f"[L4] Enabling opt-in Apple Neural Engine ANE0 (flags|=0x{HV_WIN_FLAG_ANE:x}: "
            "ANE0 + dart-ane + SPI 722)"
        )
    serial_number: str | None = None
    serial_source = "none"
    if getattr(args, "serial", None):
        serial_number = sanitize_serial_number(args.serial)
        if serial_number:
            serial_source = "--serial override"
    else:
        try:
            adt_phys = (ba.devtree - ba.virt_base + ba.phys_base) & 0xFFFFFFFFFFFFFFFF
            adt_data = iface.readmem(adt_phys, ba.devtree_size)
            live_adt = load_adt(adt_data)
            serial_number = extract_adt_serial_number(live_adt)
            if serial_number:
                serial_source = "live ADT /serial-number"
        except Exception as exc:
            print(f"[L2b] NOTE: could not read /serial-number from live ADT ({exc}); falling back gracefully")

    if serial_number:
        print(f'[L2b] Injecting FDT /serial-number = "{serial_number}" ({serial_source}) for stable SMBIOS UUID')
    else:
        print("[L2b] NOTE: /serial-number unavailable; AsiWinSmbiosDxe will use deterministic fallback")

    dtb_bytes = build_guest_dtb(
        guest_ram_base,
        guest_ram_size,
        fb_base,
        fb_w,
        fb_h,
        fb_stride,
        ramdisk_base,
        ramdisk_total,
        enable_ans_uefi=enable_ans_uefi,
        enable_tpm=enable_tpm,
        serial_number=serial_number,
    )
    (run_dir / "guest.dtb").write_bytes(dtb_bytes)

    print(f"[L2b] Writing {Path(args.efi).name} ({len(efi_bytes)} B) -> 0x{efi_load_addr:x}")
    u.compressed_writemem(efi_load_addr, efi_bytes, True)
    p.dc_cvau(efi_load_addr, len(efi_bytes))
    p.ic_ivau(efi_load_addr, len(efi_bytes))

    print(f"[L2b] Writing guest DTB ({len(dtb_bytes)} B) -> 0x{dtb_load_addr:x}")
    iface.writemem(dtb_load_addr, dtb_bytes)
    p.dc_cvau(dtb_load_addr, len(dtb_bytes))

    print("[L2b] Calling hv_init()...")
    p.hv_init()

    PTE_HW_NORMAL = (1 << 10) | (3 << 8) | (3 << 6) | (15 << 2) | 1  # 0x7FD = Normal-WB
    PTE_HW_NORMAL_NC = (1 << 10) | (3 << 8) | (3 << 6) | (5 << 2) | 1  # 0x7D5 = Normal-NC (WC)

    print(f"[L2b] Mapping guest RAM 0x{guest_ram_base:x} + 0x{guest_ram_size:x} (identity, Stage-2 HW)...")
    p.hv_map(guest_ram_base, guest_ram_base | PTE_HW_NORMAL, guest_ram_size, 1)
    if ramdisk_base is not None and ramdisk_total is not None:
        print(f"[L3] Mapping RAM-disk 0x{ramdisk_base:x} + 0x{ramdisk_total:x}...")
        p.hv_map(ramdisk_base, ramdisk_base | PTE_HW_NORMAL, ramdisk_total, 1)
    print(f"[L2b] Mapping framebuffer 0x{fb_base:x} + 0x{fb_size:x} ({'30-bit shadow -> 0x%x' % hw_fb_base if use_shadow_fb else 'direct'})...")
    p.hv_map(fb_base, fb_base | (PTE_HW_NORMAL_NC if use_shadow_fb else PTE_HW_NORMAL), fb_size, 1)

    if use_shadow_fb:
        rc_fb = p.request(P_HV_WIN_FB_SHADOW, fb_base, hw_fb_base, fb_w, fb_h, fb_stride)
        print(f"[L2b] P_HV_WIN_FB_SHADOW (0xc15) returned: {rc_fb}")
        if rc_fb != 0:
            print(f"[L2b] ERROR: hv_win_fb_shadow_init failed with rc={rc_fb}")
            return 1
    else:
        p.request(P_HV_WIN_FB_SHADOW, 0, 0, 0, 0, 0)

    if (hv_flags & 8) and mtp_fw_path and mtp_fw_path.exists():
        fw_bytes = mtp_fw_path.read_bytes()
        assert fw_addr + len(fw_bytes) <= ram_end, (
            f"MTP firmware @ 0x{fw_addr:x}+{len(fw_bytes):#x} exceeds ram_end 0x{ram_end:x}"
        )
        print(f"[L4] Uploading trackpad firmware {mtp_fw_path.name} ({len(fw_bytes)} B) -> 0x{fw_addr:x}...")
        iface.writemem(fw_addr, fw_bytes)
        p.dc_cvau(fw_addr, len(fw_bytes))
        rc_fw = p.request(P_HV_WIN_MTP_FW, fw_addr, len(fw_bytes))
        print(f"[L4] P_HV_WIN_MTP_FW (0xc16) returned: {rc_fw}")

    print(f"[L2b] Calling P_HV_WIN_INIT (0xc14, flags=0x{hv_flags:x})...")
    if hasattr(iface, "dev") and hasattr(iface.dev, "timeout"):
        iface.dev.timeout = 20.0
    rc = p.request(P_HV_WIN_INIT, hv_flags)
    print(f"[L2b] P_HV_WIN_INIT returned: {rc}")
    if rc != 0:
        print(f"[L2b] ERROR: hv_win_init failed with rc={rc}")
        return 1

    # Reset EL1 guest CPU state so warm exit-guest -> boot-uefi runs start pristine (MMU off, timers off)
    print("[L2b] Resetting EL1 guest sysregs (MMU off, timers off, VBAR=0)...")
    u.msr(SCTLR_EL12, 0x30D00800)
    u.msr(TTBR0_EL12, 0)
    u.msr(TTBR1_EL12, 0)
    u.msr(TCR_EL12, 0)
    u.msr(MAIR_EL12, 0)
    u.msr(VBAR_EL12, 0)
    u.msr(CPACR_EL12, 0x300000)
    u.msr(CNTV_CTL_EL02, 0)
    u.msr(CNTP_CTL_EL02, 0)
    u.msr(CNTVOFF_EL2, 0)

    print(f"[L2b] Starting EL1 guest via hv_start(0x{efi_load_addr:x}, x0=0x{dtb_load_addr:x})...")
    print(f"[L2b] Streaming live console to {log_path} for {args.timeout}s...")

    # Send hv_start and capture live console + any proxy exception events
    with open(log_path, "w", encoding="utf-8", errors="replace") as logf:
        def capture_text(text: str):
            logf.write(text)
            logf.flush()
            sys.stdout.write(text)
            sys.stdout.flush()

        iface.tty_log = logf
        exc_hit = []

        def on_exc(reason, code, info_ptr):
            msg = f"\n[L2b-EXC] reason={reason} code={code} info=0x{info_ptr:x}\n"
            capture_text(msg)
            if info_ptr:
                try:
                    raw = iface.readmem(info_ptr, 368)
                    regs = struct.unpack_from("<31Q", raw, 0)
                    # struct exc_info: regs[31], spsr (31*8? shifted +8 by elr_phys/pad -> +32*8)
                    spsr, elr, esr, far = struct.unpack_from("<4Q", raw, 32 * 8)
                    capture_text(
                        f"[L2b-EXC] ELR=0x{elr:016x} ESR=0x{esr:016x} (EC=0x{(esr >> 26) & 0x3f:02x}) "
                        f"FAR=0x{far:016x} SPSR=0x{spsr:016x}\n"
                        f"[L2b-EXC] x0=0x{regs[0]:016x} x1=0x{regs[1]:016x} x2=0x{regs[2]:016x} x3=0x{regs[3]:016x}\n"
                    )
                except Exception as ex:
                    capture_text(f"[L2b-EXC] failed to read exc_info: {ex}\n")
            exc_hit.append((reason, code, info_ptr))
            raise RuntimeError(f"Guest/HV exception: {reason} {code}")

        for r in (START.EXCEPTION, START.EXCEPTION_LOWER):
            for c in (EXC.SYNC, EXC.IRQ, EXC.FIQ, EXC.SERROR):
                iface.set_handler(r, c, on_exc)
        for hv_code in range(0, 12):
            iface.set_handler(START.HV, hv_code, on_exc)

        iface.dev.timeout = max(float(args.timeout), 5.0)
        try:
            p.hv_start(efi_load_addr, dtb_load_addr, 0, 0, 0)
        except Exception as exc:
            capture_text(f"\n[L2b] hv_start returned/event: {exc}\n")

        if not exc_hit:
            iface.dev.timeout = 0.25
            t_end = time.monotonic() + min(args.timeout, 10)
            while time.monotonic() < t_end:
                try:
                    chunk = iface.dev.read(4096)
                    if chunk:
                        capture_text(chunk.decode("utf-8", errors="replace"))
                except Exception:
                    time.sleep(0.05)

        iface.tty_log = None

    print(f"\n[L2b] Live capture saved to {log_path}")
    return 0


def resolve_hv_win_flags(args: argparse.Namespace) -> int:
    """Resolve effective P_HV_WIN_INIT flags bitmask from CLI arguments."""
    hv_flags = int(getattr(args, "flags", 0))
    if getattr(args, "enable_tpm", False):
        hv_flags |= HV_WIN_FLAG_VTPM
    if getattr(args, "tso", False):
        hv_flags |= HV_WIN_FLAG_TSO
    if getattr(args, "agx_wddm", False):
        hv_flags |= HV_WIN_FLAG_AGX_WDDM
    if getattr(args, "media", False):
        hv_flags |= HV_WIN_FLAG_MEDIA
    if getattr(args, "ane", False):
        hv_flags |= HV_WIN_FLAG_ANE
    return hv_flags


def build_arg_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dev", default=DEFAULT_DEV)
    sub = ap.add_subparsers(dest="cmd", required=True)

    c1 = sub.add_parser("chainload")
    c1.add_argument("--macho", default=str(DEFAULT_MACHO))
    c1.add_argument("--no-pristine-adt", action="store_true")

    c2 = sub.add_parser("boot-uefi")
    c2.add_argument("--efi", default=str(DEFAULT_EFI))
    c2.add_argument("--winram", default=None, help="Optional winram.img path for L3")
    c2.add_argument("--reuse-winram", action="store_true", help="Skip upload if WRAMDSK1 already in M2 RAM")
    c2.add_argument(
        "--flags",
        type=lambda s: int(s, 0),
        default=0,
        help=(
            "hv_win_init flags (1=PCIe, 2=xHCI, 4=ANS2 NVMe, 8=DockChannel MTP, "
            "16=AGX MMIO, 32=vTPM CRB, 64=Apple HW TSO, 0x1000=AGX WDDM, "
            "0x400000=MED0 Media, 0x800000=ANE0 NPU; 0xF=L4)"
        ),
    )
    c2.add_argument("--enable-tpm", action="store_true", help="Enable EL2 vTPM 2.0 CRB (flags |= 32) and inject tpm@f4000000 FDT node for EDK2 TPM0/TPM2 ACPI")
    c2.add_argument("--tso", action="store_true", help="Enable optional Apple Hardware TSO mode on M1/M2 (flags |= 64)")
    c2.add_argument(
        "--agx-wddm",
        action="store_true",
        help="Enable Phase-2 T8112/G14G AGX WDDM handoff (flags |= 0x1000: EL2 UAT/HwData/PS_GFX + UEFI AGBP 1 GiB pool + ACPI APG08112 SSDT)",
    )
    c2.add_argument(
        "--media",
        action="store_true",
        help="Enable opt-in Hardware Media MED0 (flags |= 0x400000: AVD0/AVE0/AJP0/1 + DARTs + SPI 719..721)",
    )
    c2.add_argument(
        "--ane",
        action="store_true",
        help="Enable opt-in Apple Neural Engine ANE0 (flags |= 0x800000: ANE0 + dart-ane + SPI 722)",
    )
    c2.add_argument(
        "--ram-gb",
        type=str,
        default="4",
        help="Guest RAM size in GiB ('max' or integer/float aligned down to 32 MiB; e.g. 8, 14.5, max; default 4)",
    )
    c2.add_argument("--ans-uefi", action="store_true", help="Also expose internal ANS2 NVMe to UEFI AppleAnsDxe when --winram is set")
    c2.add_argument("--mtp-fw", default=str(DEFAULT_MTP_FW), help="Trackpad firmware blob (tpmtfw-j413.bin) for flags&8")
    c2.add_argument("--direct-fb", action="store_true", help="Disable 30-bit true-color shadow FB blitter")
    c2.add_argument("--serial", default=None, help="Optional FDT /serial-number override (defaults to live Mac ADT /serial-number)")
    c2.add_argument("--timeout", type=int, default=20)
    c2.add_argument("--label", default="l2-selftest")

    sub.add_parser("exit-guest")
    sub.add_parser("cold-reboot")
    return ap


def main() -> int:
    ap = build_arg_parser()
    args = ap.parse_args()
    if args.cmd == "chainload":
        return cmd_chainload(args)
    if args.cmd == "exit-guest":
        return cmd_exit_guest(args)
    if args.cmd == "cold-reboot":
        safe_dev = assert_safe_tty(args.dev)
        m = _import_m1n1()
        iface, p, _ = open_proxy(safe_dev)
        print("[COLD-REBOOT] Requesting clean p.reboot()...")
        try:
            p.reboot()
        except Exception as e:
            print(f"[COLD-REBOOT] triggered: {e}")
        time.sleep(6)
        for i in range(40):
            if os.path.exists(safe_dev):
                try:
                    i2 = m["UartInterface"](device=safe_dev, debug=False)
                    i2.dev.timeout = 1.5
                    i2.nop()
                    print(f"[COLD-REBOOT] M2 Air back in cold m1n1 proxy after {6 + i}s!")
                    return 0
                except Exception:
                    pass
            time.sleep(1)
        print("[COLD-REBOOT] Timed out waiting for M2 Air proxy")
        return 1
    return cmd_boot_uefi(args)


if __name__ == "__main__":
    sys.exit(main())
