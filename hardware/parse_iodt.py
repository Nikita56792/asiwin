#!/usr/bin/env python3
"""Reproducible Apple IODeviceTree parser for MacBook Pro 16" M4 Max (Mac16,5 / J616c / T6041).

Parses `ioreg -p IODeviceTree -l` text dumps, decodes Apple binary little-endian
properties (`reg`, `ranges`, `interrupts`, `compatible`, CPU cluster/MPIDR topology,
PCIe apertures, DART/SART/NVMe/Display/GPU/MTP/Audio/SMC/I2C/pinctrl blocks),
cross-validates translated physical addresses against `IODeviceMemory` and
`docs/t604x.md`, and emits:
  - Structured JSON hardware manifest (`t6041_mac16_5.json`)
  - Freestanding C11 hardware header (`t6041_mac16_5.h`)

No third-party dependencies. PII fields (serial numbers, UUIDs, UDIDs, ECID,
MAC addresses) are deliberately excluded from all generated outputs.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any


# ---------------------------------------------------------------------------
# Low-level IODeviceTree text parser
# ---------------------------------------------------------------------------

NODE_RE = re.compile(r"^([ |]*)\+-o ([^ ]+)  <class ([^,]+), id (0x[0-9a-fA-F]+),")
PROP_RE = re.compile(r'^[ |]+"([^"]+)" = (.*)$')
HEX_RE = re.compile(r"^<([0-9a-fA-F]+)>$")
STR_LIST_RE = re.compile(r'^<(".*")>$')
IODEVMEM_PAIR_RE = re.compile(r'\{"address"=(\d+),"length"=(\d+)\}')


@dataclass
class IODTNode:
    name: str
    cls: str
    obj_id: str
    depth: int
    line_no: int
    parent: IODTNode | None = None
    props: dict[str, str] = field(default_factory=dict)
    children: list[IODTNode] = field(default_factory=list)

    def path(self) -> str:
        parts = []
        n: IODTNode | None = self
        while n is not None and n.name != "__ROOT__":
            parts.append(n.name)
            n = n.parent
        return "/" + "/".join(reversed(parts))

    def child_by_prefix(self, prefix: str) -> IODTNode | None:
        for ch in self.children:
            if ch.name == prefix or ch.name.startswith(prefix):
                return ch
        return None

    def children_by_prefix(self, prefix: str) -> list[IODTNode]:
        return [ch for ch in self.children if ch.name == prefix or ch.name.startswith(prefix)]


def parse_iodt_file(path: str) -> IODTNode:
    root = IODTNode("__ROOT__", "", "0x0", -1, 0)
    stack: list[IODTNode] = [root]
    cur = root

    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line_no, raw_line in enumerate(f, 1):
            line = raw_line.rstrip("\r\n")
            nm = NODE_RE.match(line)
            if nm:
                depth = len(nm.group(1))
                while stack and stack[-1].depth >= depth:
                    stack.pop()
                node = IODTNode(
                    name=nm.group(2),
                    cls=nm.group(3),
                    obj_id=nm.group(4),
                    depth=depth,
                    line_no=line_no,
                    parent=stack[-1],
                )
                stack[-1].children.append(node)
                stack.append(node)
                cur = node
                continue

            pm = PROP_RE.match(line)
            if pm:
                cur.props[pm.group(1)] = pm.group(2).strip()

    return root


# ---------------------------------------------------------------------------
# Binary property decoders (Apple ADT little-endian format)
# ---------------------------------------------------------------------------

def raw_bytes(node: IODTNode, key: str) -> bytes | None:
    val = node.props.get(key)
    if val is None:
        return None
    if val == "<>":
        return b""
    m = HEX_RE.match(val)
    if m:
        return bytes.fromhex(m.group(1))
    # Handle <"ascii"> single string encoded as raw bytes
    if val.startswith('<"') and val.endswith('">'):
        parts = re.findall(r'"([^"]*)"', val[1:-1])
        return b"\x00".join(p.encode("utf-8") for p in parts) + b"\x00"
    return None


def decode_u32(node: IODTNode, key: str) -> int | None:
    val = node.props.get(key)
    if val is None:
        return None
    if val.isdigit():
        return int(val)
    b = raw_bytes(node, key)
    if b is not None and len(b) >= 4:
        return struct.unpack_from("<I", b, 0)[0]
    return None


def decode_u64(node: IODTNode, key: str) -> int | None:
    val = node.props.get(key)
    if val is None:
        return None
    if val.isdigit():
        return int(val)
    b = raw_bytes(node, key)
    if b is not None and len(b) >= 8:
        return struct.unpack_from("<Q", b, 0)[0]
    if b is not None and len(b) == 4:
        return struct.unpack_from("<I", b, 0)[0]
    return None


def decode_u32_list(node: IODTNode, key: str) -> list[int]:
    b = raw_bytes(node, key)
    if not b or len(b) < 4:
        return []
    cnt = len(b) // 4
    return list(struct.unpack_from(f"<{cnt}I", b, 0))


def decode_string_list(node: IODTNode, key: str) -> list[str]:
    val = node.props.get(key)
    if val is None:
        return []
    m = STR_LIST_RE.match(val)
    if m:
        return re.findall(r'"([^"]*)"', m.group(1))
    if val.startswith('"') and val.endswith('"'):
        return [val[1:-1]]
    b = raw_bytes(node, key)
    if b:
        parts = [p.decode("utf-8", errors="replace") for p in b.split(b"\x00") if p]
        return parts
    return []


def decode_string(node: IODTNode, key: str) -> str | None:
    lst = decode_string_list(node, key)
    return lst[0] if lst else None


def decode_iodevice_memory(node: IODTNode) -> list[tuple[int, int]]:
    val = node.props.get("IODeviceMemory")
    if not val:
        return []
    return [(int(a), int(l)) for a, l in IODEVMEM_PAIR_RE.findall(val)]


def get_cells(node: IODTNode | None) -> tuple[int, int]:
    """Return (#address-cells, #size-cells) declared on a bus node."""
    if node is None:
        return (2, 2)
    ac = decode_u32(node, "#address-cells")
    sc = decode_u32(node, "#size-cells")
    return (ac if ac is not None else 2, sc if sc is not None else 2)


def decode_bus_ranges_64(bus_node: IODTNode) -> list[dict[str, int]]:
    """Decode (child_addr: u64, parent_addr: u64, size: u64) ranges table."""
    b = raw_bytes(bus_node, "ranges")
    if not b or len(b) % 24 != 0:
        return []
    out = []
    for off in range(0, len(b), 24):
        child_addr, parent_addr, size = struct.unpack_from("<QQQ", b, off)
        out.append({
            "child_addr": child_addr,
            "parent_addr": parent_addr,
            "size": size,
        })
    return out


def decode_pcie_ranges(pcie_node: IODTNode) -> list[dict[str, Any]]:
    """Decode Apple PCIe 7-cell ranges: (flags: u32, bus: u64, host: u64, size: u64)."""
    b = raw_bytes(pcie_node, "ranges")
    if not b or len(b) % 28 != 0:
        return []
    out = []
    for off in range(0, len(b), 28):
        flags, bus_lo, bus_hi, host_lo, host_hi, size_lo, size_hi = struct.unpack_from("<7I", b, off)
        bus_addr = bus_lo | (bus_hi << 32)
        host_addr = host_lo | (host_hi << 32)
        size = size_lo | (size_hi << 32)
        space_code = (flags >> 24) & 0x3
        prefetchable = bool((flags >> 30) & 0x1)
        space_name = {0: "config", 1: "io", 2: "mmio32", 3: "mmio64"}.get(space_code, f"space_{space_code}")
        out.append({
            "flags": hex(flags),
            "space": space_name,
            "prefetchable": prefetchable,
            "bus_addr": hex(bus_addr),
            "host_addr": hex(host_addr),
            "size": hex(size),
            "translation_host_minus_bus": hex(host_addr - bus_addr),
            "_bus_addr": bus_addr,
            "_host_addr": host_addr,
            "_size": size,
        })
    return out


def translate_address(addr: int, bus_node: IODTNode | None) -> int:
    """Translate a child address upward through ancestor 2-cell/2-cell `ranges`."""
    cur_addr = addr
    cur_bus = bus_node
    while cur_bus is not None and cur_bus.name != "__ROOT__":
        ac, sc = get_cells(cur_bus)
        pac, _ = get_cells(cur_bus.parent)
        if ac == 2 and pac == 2 and sc == 2 and "ranges" in cur_bus.props:
            ranges = decode_bus_ranges_64(cur_bus)
            for r in ranges:
                c = r["child_addr"]
                s = r["size"]
                if c <= cur_addr < c + s:
                    cur_addr = r["parent_addr"] + (cur_addr - c)
                    break
        cur_bus = cur_bus.parent
    return cur_addr


def decode_reg_entries(node: IODTNode) -> list[dict[str, Any]]:
    """Decode `reg` on `node` using parent `#address-cells`/`#size-cells` and `ranges`."""
    b = raw_bytes(node, "reg")
    if not b:
        return []
    ac, sc = get_cells(node.parent)
    entry_bytes = (ac + sc) * 4
    if entry_bytes == 0 or len(b) < entry_bytes:
        return []

    out = []
    for off in range(0, len(b) - (len(b) % entry_bytes), entry_bytes):
        addr_cells = struct.unpack_from(f"<{ac}I", b, off)
        size_cells = struct.unpack_from(f"<{sc}I", b, off + ac * 4) if sc else ()
        raw_addr = 0
        for idx, cell in enumerate(addr_cells):
            raw_addr |= cell << (32 * idx)
        raw_size = 0
        for idx, cell in enumerate(size_cells):
            raw_size |= cell << (32 * idx)

        phys_addr = translate_address(raw_addr, node.parent) if ac == 2 else raw_addr
        out.append({
            "index": off // entry_bytes,
            "raw_addr": hex(raw_addr),
            "base": hex(phys_addr),
            "size": hex(raw_size),
            "_base": phys_addr,
            "_size": raw_size,
        })
    return out


def strip_internal(obj: Any) -> Any:
    """Recursively remove internal `_`-prefixed numeric helper keys for JSON output."""
    if isinstance(obj, dict):
        return {k: strip_internal(v) for k, v in obj.items() if not k.startswith("_")}
    if isinstance(obj, list):
        return [strip_internal(v) for v in obj]
    return obj


def summarize_device(node: IODTNode) -> dict[str, Any]:
    regs = decode_reg_entries(node)
    irqs = decode_u32_list(node, "interrupts")
    compat = decode_string_list(node, "compatible")
    iodm = decode_iodevice_memory(node)
    entry: dict[str, Any] = {
        "node": node.name,
        "compatible": compat,
        "regs": regs,
        "irqs": irqs,
    }
    if iodm:
        entry["_iodevice_memory"] = iodm
    return entry


# ---------------------------------------------------------------------------
# High-level Mac16,5 / T6041 manifest extractor
# ---------------------------------------------------------------------------

def extract_manifest(root: IODTNode, source_path: str) -> dict[str, Any]:
    ioreg_root = root.children[0]  # Root
    dt = ioreg_root.child_by_prefix("device-tree")
    if dt is None:
        raise RuntimeError("device-tree node not found")

    chosen = dt.child_by_prefix("chosen")
    cpus_node = dt.child_by_prefix("cpus")
    arm_io = dt.child_by_prefix("arm-io")
    if chosen is None or cpus_node is None or arm_io is None:
        raise RuntimeError("Missing chosen/cpus/arm-io nodes")

    # Machine & DRAM metadata (PII-free)
    chip_id = decode_u32(chosen, "chip-id")
    dram_base = decode_u64(chosen, "dram-base")
    dram_size = decode_u64(chosen, "dram-size")
    ref_clk = decode_u32(dt, "clock-frequency")

    vram_node = dt.child_by_prefix("vram@")
    pram_node = dt.child_by_prefix("pram@")
    vram_regs = decode_reg_entries(vram_node) if vram_node else []
    pram_regs = decode_reg_entries(pram_node) if pram_node else []

    platform = {
        "model": decode_string(dt, "model"),
        "target_type": decode_string(dt, "target-type"),
        "target_sub_type": decode_string(dt, "target-sub-type"),
        "platform_name": decode_string(dt, "platform-name"),
        "marketing_name": "MacBook Pro (16-inch, M4 Max)",
        "soc": "T6041",
        "chip_id": hex(chip_id) if chip_id is not None else None,
        "soc_generation": decode_string(arm_io, "soc-generation"),
        "chip_revision": hex(decode_u32(arm_io, "chip-revision") or 0),
        "fuse_revision": hex(decode_u32(arm_io, "fuse-revision") or 0),
        "die_count": decode_u32(arm_io, "die-count"),
        "ref_clock_hz": ref_clk,
        "dram": {
            "base": hex(dram_base or 0),
            "size": hex(dram_size or 0),
            "size_gb": (dram_size or 0) // (1024 ** 3),
            "type": decode_string(chosen, "dram-type"),
            "ecc": bool(decode_u32(chosen, "dram-ecc")),
            "_base": dram_base or 0,
            "_size": dram_size or 0,
        },
        "vram_framebuffer": vram_regs[0] if vram_regs else None,
        "pram": pram_regs[0] if pram_regs else None,
        "vgic_hypervisor_42bit": {
            "gicd_base": "0x5000000000",
            "gicd_size": "0x10000",
            "gicr_base": "0x5100000000",
            "gicr_stride": "0x20000",
            "gicr_total_size": hex(16 * 0x20000),
            "gits_base": "0x5200000000",
            "note": "Chosen by m1n1 hypervisor for >36-bit PA SoCs",
        },
        "device_tree_tag": decode_string(dt, "device-tree-tag"),
        "firmware_version": decode_string(chosen, "system-firmware-version"),
    }

    # CPUs & cluster topology
    cpu_list = []
    clusters_map: dict[int, dict[str, Any]] = {}
    for cn in cpus_node.children:
        if not cn.name.startswith("cpu"):
            continue
        cpu_id = decode_u32(cn, "cpu-id")
        cluster_id = decode_u32(cn, "cluster-id")
        cluster_core_id = decode_u32(cn, "cluster-core-id")
        die_id = decode_u32(cn, "die-id") or 0
        ctype = decode_string(cn, "cluster-type") or "?"
        adt_reg = decode_u32(cn, "reg")
        if adt_reg is None:
            continue
        # Architectural MPIDR_EL1 on Apple Silicon:
        #   Aff0 = core within cluster (bits 7:0)
        #   Aff1 = cluster id (bits 15:8)
        #   Aff2 = 1 for P-cores (MPIDR_CORE_TYPE_P = BIT(16)), 0 for E-cores
        mpidr = (0x10000 if ctype == "P" else 0) | (adt_reg & 0xFFFF)
        l2_size = decode_u32(cn, "l2-cache-size") or 0
        irqs = decode_u32_list(cn, "interrupts")

        cpu_impl = raw_bytes(cn, "cpu-impl-reg")
        acc_impl = raw_bytes(cn, "acc-impl-reg")
        cpm_impl = raw_bytes(cn, "cpm-impl-reg")
        coresight = raw_bytes(cn, "coresight-reg")

        def unpack_pair(b: bytes | None) -> dict[str, str] | None:
            if b and len(b) >= 16:
                a, s = struct.unpack_from("<QQ", b, 0)
                return {"base": hex(a), "size": hex(s)}
            return None

        cpu_entry = {
            "cpu_id": cpu_id,
            "name": cn.name,
            "die_id": die_id,
            "cluster_id": cluster_id,
            "cluster_core_id": cluster_core_id,
            "cluster_type": ctype,
            "efficiency_class": 0 if ctype == "E" else 1,
            "adt_reg": hex(adt_reg),
            "mpidr": hex(mpidr),
            "_mpidr": mpidr,
            "adt_compatible": decode_string_list(cn, "compatible"),
            "dts_compatible": "apple,brava-e" if ctype == "E" else "apple,brava-p",
            "midr_part": "0x58" if ctype == "E" else "0x59",
            "irq": irqs[0] if irqs else None,
            "l2_cache_bytes": l2_size,
            "cpu_impl_reg": unpack_pair(cpu_impl),
            "acc_impl_reg": unpack_pair(acc_impl),
            "cpm_impl_reg": unpack_pair(cpm_impl),
            "coresight_reg": unpack_pair(coresight),
        }
        cpu_list.append(cpu_entry)

        if cluster_id is not None:
            if cluster_id not in clusters_map:
                clusters_map[cluster_id] = {
                    "cluster_id": cluster_id,
                    "type": ctype,
                    "efficiency_class": 0 if ctype == "E" else 1,
                    "dts_compatible": "apple,brava-e" if ctype == "E" else "apple,brava-p",
                    "midr_part": "0x58" if ctype == "E" else "0x59",
                    "l2_cache_bytes": l2_size,
                    "l2_cache_mb": l2_size // (1024 * 1024),
                    # L1 cache sizes are architectural for M4 Brava cores (not emitted as ADT props)
                    "l1i_cache_bytes_arch": 131072 if ctype == "E" else 196608,
                    "l1d_cache_bytes_arch": 65536 if ctype == "E" else 131072,
                    "cores": [],
                    "mpidrs": [],
                }
            clusters_map[cluster_id]["cores"].append(cpu_id)
            clusters_map[cluster_id]["mpidrs"].append(hex(mpidr))

    cpu_list.sort(key=lambda c: c["cpu_id"])
    clusters = [clusters_map[k] for k in sorted(clusters_map)]
    for cl in clusters:
        cl["core_count"] = len(cl["cores"])

    cpu_topology = {
        "max_cpus": decode_u32(cpus_node, "max_cpus"),
        "cluster_count": decode_u32(cpus_node, "cpu-cluster-count"),
        "e_core_count": decode_u32(cpus_node, "e-core-count"),
        "p_core_count": decode_u32(cpus_node, "p-core-count"),
        "layout_summary": "4E + 6P + 6P (16 cores, 3 clusters)",
        "clusters": clusters,
        "cpus": cpu_list,
    }

    # arm-io bus ranges
    arm_io_ranges = [
        {
            "child_addr": hex(r["child_addr"]),
            "parent_addr": hex(r["parent_addr"]),
            "size": hex(r["size"]),
            "_child_addr": r["child_addr"],
            "_parent_addr": r["parent_addr"],
            "_size": r["size"],
        }
        for r in decode_bus_ranges_64(arm_io)
    ]

    # Helper to find arm-io child
    def req_node(prefix: str) -> IODTNode:
        n = arm_io.child_by_prefix(prefix)
        if n is None:
            raise RuntimeError(f"Required arm-io child not found: {prefix}")
        return n

    # Core devices: AIC3, PMGR, Watchdog, UART0, DockChannel UART
    aic_node = req_node("aic@")
    aic_regs = decode_reg_entries(aic_node)
    aic_base = aic_regs[0]["_base"]
    aic_iack_off = decode_u64(aic_node, "aic-iack-offset") or 0
    aic_info = {
        "node": aic_node.name,
        "compatible": decode_string_list(aic_node, "compatible"),
        "dts_compatible": "apple,t6041-aic3",
        "base": hex(aic_base),
        "size": hex(aic_regs[0]["_size"]),
        "dts_size": "0x184000",
        "event_offset": hex(aic_iack_off),
        "event_base": hex(aic_base + aic_iack_off),
        "extint_base_offset": hex(decode_u32(aic_node, "extint-baseaddress") or 0),
        "extintrcfg_stride": hex(decode_u32(aic_node, "extintrcfg-stride") or 0),
        "intmaskset_stride": hex(decode_u32(aic_node, "intmaskset-stride") or 0),
        "intmaskclear_stride": hex(decode_u32(aic_node, "intmaskclear-stride") or 0),
        "cap0_offset": hex(decode_u32(aic_node, "cap0-offset") or 0),
        "maxnumirq_offset": hex(decode_u32(aic_node, "maxnumirq-offset") or 0),
        "main_cpus": decode_u32(aic_node, "#main-cpus"),
        "_base": aic_base,
        "_size": aic_regs[0]["_size"],
        "_event_base": aic_base + aic_iack_off,
    }
    aic_tb_node = arm_io.child_by_prefix("aic-timebase@")
    if aic_tb_node:
        tb_regs = decode_reg_entries(aic_tb_node)
        aic_info["timebase"] = tb_regs[0] if tb_regs else None

    pmgr_node = req_node("pmgr@")
    pmgr_regs = decode_reg_entries(pmgr_node)
    pmgr_info = {
        "node": pmgr_node.name,
        "compatible": decode_string_list(pmgr_node, "compatible"),
        "pmgr1_base": pmgr_regs[0]["base"],
        "pmgr1_size": pmgr_regs[0]["size"],
        "pmgr_base": pmgr_regs[2]["base"],
        "pmgr_size": pmgr_regs[2]["size"],
        "cpu_start_offset": "0x88000",
        "cpu_start_base": hex(pmgr_regs[0]["_base"] + 0x88000),
        "irqs": decode_u32_list(pmgr_node, "interrupts"),
        "reg_count": len(pmgr_regs),
        "primary_regs": pmgr_regs[:6],
        "_pmgr_base": pmgr_regs[2]["_base"],
        "_pmgr1_base": pmgr_regs[0]["_base"],
    }

    wdt_node = req_node("wdt@")
    wdt_regs = decode_reg_entries(wdt_node)
    wdt_irqs = decode_u32_list(wdt_node, "interrupts")
    wdt_info = {
        "node": wdt_node.name,
        "compatible": decode_string_list(wdt_node, "compatible"),
        "base": wdt_regs[0]["base"],
        "size": wdt_regs[0]["size"],
        "irq": wdt_irqs[0] if wdt_irqs else None,
        "regs": wdt_regs,
        "_base": wdt_regs[0]["_base"],
        "_irq": wdt_irqs[0] if wdt_irqs else None,
    }

    uart0_node = req_node("uart0@")
    uart0_regs = decode_reg_entries(uart0_node)
    uart0_irqs = decode_u32_list(uart0_node, "interrupts")
    uart0_info = {
        "node": uart0_node.name,
        "compatible": decode_string_list(uart0_node, "compatible"),
        "dts_compatible": "apple,s5l-uart",
        "base": uart0_regs[0]["base"],
        "size": uart0_regs[0]["size"],
        "irq": uart0_irqs[0] if uart0_irqs else None,
        "_base": uart0_regs[0]["_base"],
        "_size": uart0_regs[0]["_size"],
        "_irq": uart0_irqs[0] if uart0_irqs else None,
    }

    dcuart_node = arm_io.child_by_prefix("dockchannel-uart@")
    dcuart_info = summarize_device(dcuart_node) if dcuart_node else None

    # ANS2 NVMe + Mailbox + SART
    ans_node = req_node("ans@")
    ans_regs = decode_reg_entries(ans_node)
    ans_irqs = decode_u32_list(ans_node, "interrupts")
    sart_node = req_node("sart-ans@")
    sart_regs = decode_reg_entries(sart_node)

    storage = {
        "ans": {
            "node": ans_node.name,
            "compatible": decode_string_list(ans_node, "compatible"),
            "dts_compatible": "apple,t6041-nvme-ans2",
            "asc_base": ans_regs[0]["base"],
            "asc_size": ans_regs[0]["size"],
            "mailbox_base": hex(ans_regs[0]["_base"] + 0x8000),
            "nvmmu_base": ans_regs[3]["base"],
            "nvmmu_size": ans_regs[3]["size"],
            "nvme_base": ans_regs[9]["base"],
            "nvme_size": ans_regs[9]["size"],
            "nvme_secure_bar": "nvme-secure-bar" in ans_node.props,
            "mailbox_irqs": ans_irqs[:4],
            "nvme_irq": ans_irqs[4] if len(ans_irqs) > 4 else None,
            "regs": ans_regs,
            "_asc_base": ans_regs[0]["_base"],
            "_mailbox_base": ans_regs[0]["_base"] + 0x8000,
            "_nvmmu_base": ans_regs[3]["_base"],
            "_nvme_base": ans_regs[9]["_base"],
            "_nvme_irq": ans_irqs[4] if len(ans_irqs) > 4 else None,
        },
        "sart": {
            "node": sart_node.name,
            "compatible": decode_string_list(sart_node, "compatible"),
            "dts_compatible": "apple,t6041-sart",
            "sart_version": decode_u32(sart_node, "sart-version"),
            "base": sart_regs[0]["base"],
            "size": sart_regs[0]["size"],
            "regs": sart_regs,
            "_base": sart_regs[0]["_base"],
        },
    }

    # PCIe0 (apcie0) + DARTs + live PCIe endpoints
    apcie0_node = req_node("apcie0@")
    apcie0_regs = decode_reg_entries(apcie0_node)
    apcie0_bus_range = decode_u32_list(apcie0_node, "bus-range")
    apcie0_ranges = decode_pcie_ranges(apcie0_node)

    # Extract per-port bases (7 shared regs, then 7 regs per port on t6040/t6041)
    apcie0_ports = []
    num_ports = decode_u32(apcie0_node, "#ports") or 4
    for p in range(num_ports):
        base_idx = 7 + p * 7
        if base_idx + 6 < len(apcie0_regs):
            apcie0_ports.append({
                "port": p,
                "config_base": apcie0_regs[base_idx]["base"],
                "config_size": apcie0_regs[base_idx]["size"],
                "ltssm_base": apcie0_regs[base_idx + 1]["base"],
                "phy_base": apcie0_regs[base_idx + 2]["base"],
                "phy_ip_base": apcie0_regs[base_idx + 3]["base"],
            })

    # Live PCIe devices behind apcie0
    pcie0_endpoints = []
    for br in apcie0_node.children:
        if br.cls != "IOPCIDevice":
            continue
        for ep in br.children:
            if ep.cls != "IOPCIDevice":
                continue
            vid = decode_u32(ep, "vendor-id")
            did = decode_u32(ep, "device-id")
            bars = [
                {"base": hex(a), "size": hex(l)}
                for a, l in decode_iodevice_memory(ep)
            ]
            pcie0_endpoints.append({
                "bridge": br.name,
                "node": ep.name,
                "vendor_id": f"{vid:#06x}" if vid is not None else None,
                "device_id": f"{did:#06x}" if did is not None else None,
                "compatible": decode_string_list(ep, "compatible"),
                "bars": bars,
            })

    apcie_darts = []
    for dname in ("dart-apcie0@", "dart-apcie1@", "dart-apcie2@", "dart-apcie3@"):
        dn = arm_io.child_by_prefix(dname)
        if dn:
            d = summarize_device(dn)
            d["mappers"] = [ch.name for ch in dn.children]
            d["sid_count"] = decode_u32(dn, "sid-count")
            apcie_darts.append(d)

    pcie0 = {
        "node": apcie0_node.name,
        "compatible": decode_string_list(apcie0_node, "compatible"),
        "ecam_base": apcie0_regs[0]["base"],
        "ecam_size": apcie0_regs[0]["size"],
        "rc_base": apcie0_regs[1]["base"],
        "rc_size": apcie0_regs[1]["size"],
        "phy_base": apcie0_regs[2]["base"],
        "phy_size": apcie0_regs[2]["size"],
        "phy_ip_base": apcie0_regs[3]["base"],
        "phy_ip_size": apcie0_regs[3]["size"],
        "bus_range": apcie0_bus_range,
        "num_ports": num_ports,
        "msi_address": hex(decode_u64(apcie0_node, "msi-address") or 0),
        "msi_vector_offset": decode_u32(apcie0_node, "msi-vector-offset"),
        "irqs": decode_u32_list(apcie0_node, "interrupts"),
        "ranges": apcie0_ranges,
        "ports": apcie0_ports,
        "darts": apcie_darts,
        "piodma": [
            summarize_device(n)
            for n in arm_io.children
            if re.match(r"^apcie\d+-piodma@", n.name)
        ],
        "endpoints": pcie0_endpoints,
        "_ecam_base": apcie0_regs[0]["_base"],
        "_ecam_size": apcie0_regs[0]["_size"],
        "_rc_base": apcie0_regs[1]["_base"],
        "_msi_vector_offset": decode_u32(apcie0_node, "msi-vector-offset"),
    }

    # USB4 / Thunderbolt: apciec0..2, dart-apciec0..2, usb-drd0..2, dart-usb0..2, atc-phy0..3, acio0..2
    apciec_list = []
    for idx in range(4):
        cn = arm_io.child_by_prefix(f"apciec{idx}@")
        if not cn:
            continue
        cregs = decode_reg_entries(cn)
        dn = arm_io.child_by_prefix(f"dart-apciec{idx}@")
        pn = arm_io.child_by_prefix(f"apciec{idx}-piodma@")
        an = arm_io.child_by_prefix(f"acio{idx}@")
        dan = arm_io.child_by_prefix(f"dart-acio{idx}@")
        apciec_list.append({
            "index": idx,
            "node": cn.name,
            "compatible": decode_string_list(cn, "compatible"),
            "ecam_base": cregs[0]["base"],
            "ecam_size": cregs[0]["size"],
            "bus_range": decode_u32_list(cn, "bus-range"),
            "msi_address": hex(decode_u64(cn, "msi-address") or 0),
            "msi_vector_offset": decode_u32(cn, "msi-vector-offset"),
            "irqs": decode_u32_list(cn, "interrupts"),
            "ranges": decode_pcie_ranges(cn),
            "regs": cregs,
            "dart": summarize_device(dn) if dn else None,
            "piodma": summarize_device(pn) if pn else None,
            "acio": summarize_device(an) if an else None,
            "dart_acio": summarize_device(dan) if dan else None,
        })

    usb_drds = []
    for idx in range(4):
        un = arm_io.child_by_prefix(f"usb-drd{idx}@")
        dn = arm_io.child_by_prefix(f"dart-usb{idx}@")
        phyn = arm_io.child_by_prefix(f"atc-phy{idx}@")
        if not (un or dn or phyn):
            continue
        entry: dict[str, Any] = {"index": idx}
        if un:
            u = summarize_device(un)
            entry["usb_drd"] = {
                "node": u["node"],
                "compatible": u["compatible"],
                "dwc3_base": u["regs"][0]["base"],
                "dwc3_size": u["regs"][0]["size"],
                "irqs": u["irqs"],
                "regs": u["regs"],
            }
        if dn:
            d = summarize_device(dn)
            entry["dart_usb"] = {
                "node": d["node"],
                "compatible": d["compatible"],
                "base": d["regs"][0]["base"],
                "size": d["regs"][0]["size"],
                "blk_base": d["regs"][1]["base"] if len(d["regs"]) > 1 else None,
                "blk_size": d["regs"][1]["size"] if len(d["regs"]) > 1 else None,
                "irqs": d["irqs"],
                "sid_count": decode_u32(dn, "sid-count"),
                "vm_base": hex(decode_u64(dn, "vm-base") or 0),
                "vm_size": hex(decode_u64(dn, "vm-size") or 0),
                "regs": d["regs"],
            }
        if phyn:
            p = summarize_device(phyn)
            entry["atc_phy"] = {
                "node": p["node"],
                "compatible": p["compatible"],
                "base": p["regs"][0]["base"],
                "size": p["regs"][0]["size"],
                "reg_count": len(p["regs"]),
            }
        usb_drds.append(entry)

    usb4_thunderbolt = {
        "apciec": apciec_list,
        "usb_ports": usb_drds,
    }

    # Display subsystem: disp0 + dcp + dart-disp0/dart-dcp + dispext0..3 + dcpext0..3 + dart-dispext0..3/dart-dcpext0..3
    def extract_display_pipe(disp_pfx: str, dcp_pfx: str, dart_disp_pfx: str, dart_dcp_pfx: str, expert_pfx: str) -> dict[str, Any] | None:
        dn = arm_io.child_by_prefix(disp_pfx)
        if not dn:
            return None
        dcpn = arm_io.child_by_prefix(dcp_pfx)
        ddn = arm_io.child_by_prefix(dart_disp_pfx)
        dcn = arm_io.child_by_prefix(dart_dcp_pfx)
        exn = arm_io.child_by_prefix(expert_pfx)
        return {
            "disp": summarize_device(dn),
            "dcp": summarize_device(dcpn) if dcpn else None,
            "dart_disp": summarize_device(ddn) if ddn else None,
            "dart_dcp": summarize_device(dcn) if dcn else None,
            "expert": summarize_device(exn) if exn else None,
        }

    display = {
        "internal": extract_display_pipe("disp0@", "dcp@", "dart-disp0@", "dart-dcp@", "dcp0-expert@"),
        "external": [
            p for p in (
                extract_display_pipe(f"dispext{i}@", f"dcpext{i}@", f"dart-dispext{i}@", f"dart-dcpext{i}@", f"dcpext{i}-expert@")
                for i in range(4)
            ) if p is not None
        ],
        "dpxbar": [
            summarize_device(n) for n in arm_io.children if re.match(r"^atc\d+-dpxbar@", n.name)
        ],
    }

    # GPU (sgx + gfx-asc)
    sgx_node = req_node("sgx@")
    gfx_asc_node = arm_io.child_by_prefix("gfx-asc@")
    sgx_sum = summarize_device(sgx_node)
    gpu = {
        "sgx": {
            "node": sgx_sum["node"],
            "compatible": sgx_sum["compatible"],
            "base": sgx_sum["regs"][0]["base"],
            "size": sgx_sum["regs"][0]["size"],
            "regs": sgx_sum["regs"],
            "irqs": sgx_sum["irqs"],
            "architecture": "AGX G16X (M4 Max)",
            "perf_state_count": decode_u32(sgx_node, "perf-state-count"),
            "rtkit_private_vm_base": hex(decode_u64(sgx_node, "rtkit-private-vm-region-base") or 0),
            "rtkit_private_vm_size": hex(decode_u64(sgx_node, "rtkit-private-vm-region-size") or 0),
            "gfx_shared_region_base": hex(decode_u64(sgx_node, "gfx-shared-region-base") or 0),
            "gfx_shared_region_size": hex(decode_u64(sgx_node, "gfx-shared-region-size") or 0),
        },
        "gfx_asc": summarize_device(gfx_asc_node) if gfx_asc_node else None,
    }

    # Input: dockchannel-mtp + mtp + dart-mtp
    input_subsys = {
        "dockchannel_mtp": summarize_device(req_node("dockchannel-mtp@")),
        "mtp": summarize_device(req_node("mtp@")),
        "dart_mtp": summarize_device(req_node("dart-mtp@")),
    }

    # Network: wlan + bluetooth-pcie
    wlan_eps = [ep for ep in pcie0_endpoints if ep["node"].startswith("wlan")]
    bt_eps = [ep for ep in pcie0_endpoints if ep["node"].startswith("bluetooth")]
    network = {
        "wlan": {
            "pcie_endpoint": wlan_eps[0] if wlan_eps else None,
            "chip": "Broadcom BCM4387 / 14e4:4434",
            "dart": "dart-apcie0 (mapper-apcie0-wlan)",
        },
        "bluetooth_pcie": {
            "pcie_endpoint": bt_eps[0] if bt_eps else None,
            "chip": "Broadcom BCM4387 / 14e4:5f72",
            "dart": "dart-apcie0 (mapper-apcie0-bt)",
        },
    }

    # Audio: iop-audio-controller, admac, speakers (sn012776), codec (cs42l84)
    iop_audio_node = arm_io.child_by_prefix("iop-audio-controller")
    audio_streams = []
    if iop_audio_node:
        for ch in iop_audio_node.children:
            sub = [
                {"node": g.name, "compatible": decode_string_list(g, "compatible")}
                for g in ch.children
            ]
            audio_streams.append({
                "node": ch.name,
                "compatible": decode_string_list(ch, "compatible"),
                "endpoints": sub,
            })

    audio_i2c_devices = []
    i2c_controllers = []
    for n in arm_io.children:
        if re.match(r"^i2c\d+@", n.name):
            dev = summarize_device(n)
            slaves = []
            for ch in n.children:
                s_compat = decode_string_list(ch, "compatible")
                s_addr = decode_u32(ch, "reg")
                s_entry = {
                    "node": ch.name,
                    "i2c_addr": hex(s_addr) if s_addr is not None else None,
                    "compatible": s_compat,
                }
                slaves.append(s_entry)
                if any("sn012776" in c or "cs42l84" in c or "audio" in c for c in s_compat):
                    audio_i2c_devices.append({
                        "bus": n.name,
                        "bus_base": dev["regs"][0]["base"] if dev["regs"] else None,
                        **s_entry,
                    })
            dev["slaves"] = slaves
            i2c_controllers.append(dev)

    audio = {
        "iop_audio_controller": {
            "node": iop_audio_node.name if iop_audio_node else None,
            "compatible": decode_string_list(iop_audio_node, "compatible") if iop_audio_node else [],
            "streams": audio_streams,
        },
        "admac": [
            summarize_device(n) for n in arm_io.children if n.name.startswith("admac-")
        ],
        "i2c_codecs_and_amps": audio_i2c_devices,
    }

    # SMC
    smc_node = req_node("smc@")
    smc_sum = summarize_device(smc_node)
    smc = {
        "node": smc_sum["node"],
        "compatible": smc_sum["compatible"],
        "base": smc_sum["regs"][0]["base"],
        "size": smc_sum["regs"][0]["size"],
        "mailbox_base": hex(smc_sum["regs"][0]["_base"] + 0x8000),
        "irqs": smc_sum["irqs"],
        "regs": smc_sum["regs"],
    }

    # Pinctrl / GPIO
    pinctrl = {
        "ap": summarize_device(req_node("gpio0@")),
        "aop": summarize_device(req_node("aop-gpio0@")),
        "nub": summarize_device(req_node("nub-gpio0@")),
        "smc": summarize_device(req_node("smc-gpio0@")),
    }

    # Recommended UEFI / Stage-2 MMIO mapping windows covering ALL extracted devices
    mmio_windows = [
        {"name": "MMIO_SOC_LOW_GPU_DISPEXT3_USB_DISPEXT0", "base": "0x280000000", "size": "0x180000000",
         "covers": "GPU sgx/gfx-asc (0x288m), dispext3 (0x304m), USB/ATC/apciec/acio (0x380m-0x39bm), dispext0 (0x3a0m)"},
        {"name": "MMIO_SOC_MID_DISP0_PCIE0_ANS_UART_I2C", "base": "0x400000000", "size": "0x80000000",
         "covers": "disp0/dcp (0x400m), ANS/SART (0x409m-0x44dm), PCIe0 RC/DART/PHY (0x410m-0x417m), I2C/UART/SPI/PWM (0x429m)"},
        {"name": "MMIO_SOC_HIGH_AIC_PMGR_WDT_SMC_MTP_GPIO", "base": "0x500000000", "size": "0x40000000",
         "covers": "PMGR/AIC3 (0x502m), WDT/NUB (0x508m), SMC (0x50cm), AOP (0x510m), ADMAC (0x513m), MTP (0x514m), GPIO_AP (0x51cm)"},
        {"name": "MMIO_SOC_DISPEXT1_DISPEXT2", "base": "0x600000000", "size": "0x10000000",
         "covers": "dispext1/dcpext1 (0x600m-0x603m), dispext2/dcpext2 (0x604m-0x607m)"},
        {"name": "PCIE0_MMIO32_HOST", "base": "0xb80000000", "size": "0x40000000",
         "covers": "apcie0 32-bit non-prefetchable BAR window (bus 0x80000000, translation 0xb00000000)"},
        {"name": "PCIE0_PREFETCH64", "base": "0xbc0000000", "size": "0x20000000",
         "covers": "apcie0 64-bit prefetchable BAR window"},
        {"name": "APCIEC0_MMIO64_PREFETCH", "base": "0x800000000", "size": "0x200000000",
         "covers": "apciec0 (TB5/USB4 port 0) 64-bit prefetchable window"},
        {"name": "APCIEC0_MMIO32_HOST", "base": "0xa00000000", "size": "0x80000000",
         "covers": "apciec0 32-bit non-prefetchable & prefetchable windows"},
        {"name": "APCIEC1_MMIO64_PREFETCH", "base": "0xc00000000", "size": "0x200000000",
         "covers": "apciec1 (TB5/USB4 port 1) 64-bit prefetchable window"},
        {"name": "APCIEC1_MMIO32_HOST", "base": "0xe00000000", "size": "0x80000000",
         "covers": "apciec1 32-bit non-prefetchable & prefetchable windows"},
        {"name": "APCIEC2_MMIO64_PREFETCH", "base": "0x1000000000", "size": "0x200000000",
         "covers": "apciec2 (TB5/USB4 port 2) 64-bit prefetchable window"},
        {"name": "APCIEC2_MMIO32_HOST", "base": "0x1200000000", "size": "0x80000000",
         "covers": "apciec2 32-bit non-prefetchable & prefetchable windows"},
        {"name": "APCIEC0_ECAM", "base": "0x1c50000000", "size": "0x10000000",
         "covers": "apciec0 ECAM (buses 0-128)"},
        {"name": "APCIEC1_ECAM", "base": "0x1c60000000", "size": "0x10000000",
         "covers": "apciec1 ECAM (buses 0-128)"},
        {"name": "APCIEC2_ECAM", "base": "0x1c70000000", "size": "0x10000000",
         "covers": "apciec2 ECAM (buses 0-128)"},
        {"name": "PCIE0_ECAM", "base": "0x1cb0000000", "size": "0x10000000",
         "covers": "apcie0 ECAM (buses 0-8)"},
        {"name": "VGIC_GICD", "base": "0x5000000000", "size": "0x10000",
         "covers": "m1n1 vGICv3 Distributor (42-bit guest PA window)"},
        {"name": "VGIC_GICR", "base": "0x5100000000", "size": "0x200000",
         "covers": "m1n1 vGICv3 Redistributors (16 x 128 KiB)"},
    ]

    # Full flat inventory of all arm-io direct children with MMIO regs
    all_arm_io = []
    for n in arm_io.children:
        if "reg" in n.props or "interrupts" in n.props:
            all_arm_io.append(summarize_device(n))

    return {
        "schema_version": 1,
        "source": os.path.basename(source_path),
        "platform": platform,
        "cpu_topology": cpu_topology,
        "arm_io_ranges": arm_io_ranges,
        "core": {
            "aic": aic_info,
            "pmgr": pmgr_info,
            "watchdog": wdt_info,
            "uart0": uart0_info,
            "dockchannel_uart": dcuart_info,
        },
        "storage": storage,
        "pcie0": pcie0,
        "usb4_thunderbolt": usb4_thunderbolt,
        "display": display,
        "gpu": gpu,
        "input": input_subsys,
        "network": network,
        "audio": audio,
        "smc": smc,
        "i2c": i2c_controllers,
        "pinctrl": pinctrl,
        "recommended_mmio_windows": mmio_windows,
        "all_arm_io_devices": all_arm_io,
    }


# ---------------------------------------------------------------------------
# Validation: IODeviceMemory ground-truth + SiliconCamp docs/t604x.md cross-check
# ---------------------------------------------------------------------------

def validate_manifest(manifest: dict[str, Any]) -> list[str]:
    errors: list[str] = []

    def check(cond: bool, msg: str) -> None:
        if not cond:
            errors.append(msg)

    # 1. Verify every arm-io device's translated reg[] matches IODeviceMemory where lengths match
    iodm_checked = 0
    for dev in manifest["all_arm_io_devices"]:
        iodm = dev.get("_iodevice_memory")
        regs = dev.get("regs", [])
        if iodm and len(iodm) == len(regs):
            for idx, ((m_addr, m_len), r) in enumerate(zip(iodm, regs)):
                if r["_size"] == 0 and m_len == 0:
                    continue
                check(
                    r["_base"] == m_addr and r["_size"] == m_len,
                    f"IODeviceMemory mismatch on {dev['node']} reg[{idx}]: "
                    f"decoded {r['_base']:#x}+{r['_size']:#x} vs IODeviceMemory {m_addr:#x}+{m_len:#x}",
                )
                iodm_checked += 1
    check(iodm_checked >= 200, f"Too few IODeviceMemory entries validated: {iodm_checked}")

    # 2. Cross-check against SiliconCamp docs/t604x.md reference values
    topo = manifest["cpu_topology"]
    check(topo["max_cpus"] == 16, f"Expected 16 CPUs, got {topo['max_cpus']}")
    check(topo["cluster_count"] == 3, f"Expected 3 clusters, got {topo['cluster_count']}")
    check(topo["e_core_count"] == 4, f"Expected 4 E-cores, got {topo['e_core_count']}")
    check(topo["p_core_count"] == 12, f"Expected 12 P-cores, got {topo['p_core_count']}")
    expected_mpidrs = (
        [0x0, 0x1, 0x2, 0x3]
        + [0x10100 + i for i in range(6)]
        + [0x10200 + i for i in range(6)]
    )
    actual_mpidrs = [c["_mpidr"] for c in topo["cpus"]]
    check(actual_mpidrs == expected_mpidrs, f"MPIDR mismatch: {actual_mpidrs} vs {expected_mpidrs}")
    check(topo["clusters"][0]["l2_cache_bytes"] == 4 * 1024 * 1024, "Cluster 0 L2 != 4 MB")
    check(topo["clusters"][1]["l2_cache_bytes"] == 16 * 1024 * 1024, "Cluster 1 L2 != 16 MB")
    check(topo["clusters"][2]["l2_cache_bytes"] == 16 * 1024 * 1024, "Cluster 2 L2 != 16 MB")

    core = manifest["core"]
    check(core["aic"]["_base"] == 0x502400000, f"AIC3 base mismatch: {core['aic']['base']}")
    check(core["aic"]["_event_base"] == 0x502440000, f"AIC3 event mismatch: {core['aic']['event_base']}")
    check(core["pmgr"]["_pmgr_base"] == 0x502280000, f"PMGR base mismatch: {core['pmgr']['pmgr_base']}")
    check(core["pmgr"]["_pmgr1_base"] == 0x502800000, f"PMGR1 base mismatch: {core['pmgr']['pmgr1_base']}")
    check(core["uart0"]["_base"] == 0x429200000, f"UART0 base mismatch: {core['uart0']['base']}")
    check(core["uart0"]["_irq"] == 1559, f"UART0 IRQ mismatch: {core['uart0']['irq']}")
    check(core["watchdog"]["_base"] == 0x50836C000, f"WDT base mismatch: {core['watchdog']['base']}")
    check(core["watchdog"]["_irq"] == 827, f"WDT IRQ mismatch: {core['watchdog']['irq']}")

    ans = manifest["storage"]["ans"]
    sart = manifest["storage"]["sart"]
    check(ans["_asc_base"] == 0x409600000, f"ANS ASC base mismatch: {ans['asc_base']}")
    check(ans["_mailbox_base"] == 0x409608000, f"ANS mailbox mismatch: {ans['mailbox_base']}")
    check(ans["_nvme_base"] == 0x44DCC0000, f"ANS2 NVMe base mismatch: {ans['nvme_base']}")
    check(ans["_nvme_irq"] == 2583, f"ANS2 NVMe IRQ mismatch: {ans['nvme_irq']}")
    check(sorted(ans["mailbox_irqs"]) == [1530, 1531, 1532, 1533], f"ANS mailbox IRQs mismatch: {ans['mailbox_irqs']}")
    check(sart["_base"] == 0x40DC50000, f"SART base mismatch: {sart['base']}")

    pcie0 = manifest["pcie0"]
    check(pcie0["_ecam_base"] == 0x1CB0000000, f"PCIe0 ECAM mismatch: {pcie0['ecam_base']}")
    check(pcie0["_rc_base"] == 0x414000000, f"PCIe0 RC mismatch: {pcie0['rc_base']}")
    check(pcie0["_msi_vector_offset"] == 2071, f"PCIe0 MSI offset mismatch: {pcie0['msi_vector_offset']}")
    check(any(r["_host_addr"] == 0xB80000000 and r["_size"] == 0x40000000 for r in pcie0["ranges"]),
          "PCIe0 32-bit MMIO window 0xb80000000+1GB missing")
    check(any(r["_host_addr"] == 0xBC0000000 and r["_size"] == 0x20000000 for r in pcie0["ranges"]),
          "PCIe0 prefetch window 0xbc0000000+512MB missing")
    check(pcie0["darts"][0]["regs"][0]["_base"] == 0x410000000, "dart-apcie0 != 0x410000000")
    check(pcie0["darts"][1]["regs"][0]["_base"] == 0x411000000, "dart-apcie1 != 0x411000000")

    pin = manifest["pinctrl"]
    check(pin["ap"]["regs"][0]["_base"] == 0x51C000000, "pinctrl ap != 0x51c000000")
    check(pin["aop"]["regs"][0]["_base"] == 0x510824000, "pinctrl aop != 0x510824000")
    check(pin["nub"]["regs"][0]["_base"] == 0x5081E4000, "pinctrl nub != 0x5081e4000")
    check(pin["smc"]["regs"][0]["_base"] == 0x50C824000, "pinctrl smc != 0x50c824000")

    # I2C IRQ/base check against docs/t604x.md: I2C0..8 at 0x4290x0000 (stride 0x4000), IRQs 1575..1583
    for i2c in manifest["i2c"]:
        m = re.match(r"^i2c(\d+)@", i2c["node"])
        if m:
            idx = int(m.group(1))
            expected_base = 0x429010000 + idx * 0x4000
            expected_irq = 1575 + idx
            check(i2c["regs"][0]["_base"] == expected_base,
                  f"I2C{idx} base {i2c['regs'][0]['base']} != {expected_base:#x}")
            check(i2c["irqs"][0] == expected_irq,
                  f"I2C{idx} IRQ {i2c['irqs'][0]} != {expected_irq}")

    # Ref clock 24 MHz
    check(manifest["platform"]["ref_clock_hz"] == 24_000_000, "ref_clock_hz != 24 MHz")

    # Confirm newly discovered subsystems are populated and non-zero
    check(len(manifest["usb4_thunderbolt"]["apciec"]) == 3, "Expected 3 apciec controllers")
    check(len(manifest["usb4_thunderbolt"]["usb_ports"]) == 4, "Expected 4 USB/ATC port entries")
    check(manifest["display"]["internal"] is not None, "Missing internal disp0")
    check(len(manifest["display"]["external"]) == 4, "Expected 4 dispext pipes")
    check(manifest["gpu"]["sgx"]["regs"][0]["_base"] == 0x288000000, "GPU sgx != 0x288000000")
    check(manifest["input"]["dockchannel_mtp"]["regs"][0]["_base"] == 0x514B00000, "dockchannel-mtp != 0x514b00000")

    if not errors:
        print(f"[OK] Validation passed: {iodm_checked} IODeviceMemory regions + all docs/t604x.md reference checks matched.")
    return errors


# ---------------------------------------------------------------------------
# Freestanding C11 header generator
# ---------------------------------------------------------------------------

def generate_c_header(manifest: dict[str, Any]) -> str:
    p = manifest["platform"]
    topo = manifest["cpu_topology"]
    core = manifest["core"]
    ans = manifest["storage"]["ans"]
    sart = manifest["storage"]["sart"]
    pcie0 = manifest["pcie0"]
    usb_ports = manifest["usb4_thunderbolt"]["usb_ports"]
    apciec = manifest["usb4_thunderbolt"]["apciec"]
    disp0 = manifest["display"]["internal"]
    dispexts = manifest["display"]["external"]
    gpu = manifest["gpu"]
    inp = manifest["input"]
    smc = manifest["smc"]
    pin = manifest["pinctrl"]
    audio = manifest["audio"]

    def u64_hex(hex_str: str) -> str:
        return f"0x{int(hex_str, 16):X}ULL"

    def u32_val(v: int) -> str:
        return f"{v}U"

    lines: list[str] = [
        "/* SPDX-License-Identifier: BSD-2-Clause-Patent */",
        "/*",
        " * Apple T6041 (M4 Max) / Mac16,5 (J616c) Hardware Manifest Header",
        " *",
        " * Auto-generated by hardware/parse_iodt.py from live Mac16,5 IODeviceTree dump",
        " * and cross-validated against IODeviceMemory and SiliconCamp docs/t604x.md.",
        " * Freestanding C11 header (requires only <stdint.h>).",
        " */",
        "",
        "#ifndef T6041_MAC16_5_H_",
        "#define T6041_MAC16_5_H_",
        "",
        "#include <stdint.h>",
        "",
        "/* ==========================================================================",
        " * Platform & Memory",
        " * ========================================================================== */",
        f"#define T6041_CHIP_ID                     {u32_val(int(p['chip_id'], 16))}  /* 0x6041 */",
        f"#define T6041_REF_CLOCK_HZ                {u32_val(p['ref_clock_hz'])}",
        f"#define T6041_DRAM_BASE                   {u64_hex(p['dram']['base'])}",
        f"#define T6041_MAC16_5_DRAM_SIZE           {u64_hex(p['dram']['size'])}",
        f"#define T6041_MAC16_5_VRAM_FB_BASE        {u64_hex(p['vram_framebuffer']['base'])}",
        f"#define T6041_MAC16_5_VRAM_FB_SIZE        {u64_hex(p['vram_framebuffer']['size'])}",
        "",
        "/* ==========================================================================",
        " * CPU Topology (16-core M4 Max: 4E + 6P + 6P)",
        " * ========================================================================== */",
        f"#define T6041_CPU_COUNT                   {u32_val(topo['max_cpus'])}",
        f"#define T6041_CLUSTER_COUNT               {u32_val(topo['cluster_count'])}",
        f"#define T6041_E_CORE_COUNT                {u32_val(topo['e_core_count'])}",
        f"#define T6041_P_CORE_COUNT                {u32_val(topo['p_core_count'])}",
        f"#define T6041_CLUSTER0_CORE_COUNT         {u32_val(topo['clusters'][0]['core_count'])}",
        f"#define T6041_CLUSTER1_CORE_COUNT         {u32_val(topo['clusters'][1]['core_count'])}",
        f"#define T6041_CLUSTER2_CORE_COUNT         {u32_val(topo['clusters'][2]['core_count'])}",
        f"#define T6041_CLUSTER0_L2_SIZE            {u64_hex(hex(topo['clusters'][0]['l2_cache_bytes']))}",
        f"#define T6041_CLUSTER1_L2_SIZE            {u64_hex(hex(topo['clusters'][1]['l2_cache_bytes']))}",
        f"#define T6041_CLUSTER2_L2_SIZE            {u64_hex(hex(topo['clusters'][2]['l2_cache_bytes']))}",
        "#define T6041_MIDR_PART_ECORE             0x58U",
        "#define T6041_MIDR_PART_PCORE             0x59U",
        "",
        "#define T6041_CPU_MPIDR_LIST \\",
        "    { \\",
        "        0x00000ULL, 0x00001ULL, 0x00002ULL, 0x00003ULL, \\",
        "        0x10100ULL, 0x10101ULL, 0x10102ULL, 0x10103ULL, 0x10104ULL, 0x10105ULL, \\",
        "        0x10200ULL, 0x10201ULL, 0x10202ULL, 0x10203ULL, 0x10204ULL, 0x10205ULL  \\",
        "    }",
        "",
        "/* ==========================================================================",
        " * Hypervisor vGICv3 Window (42-bit Guest PA)",
        " * ========================================================================== */",
        "#define T6041_VGIC_GICD_BASE              0x5000000000ULL",
        "#define T6041_VGIC_GICD_SIZE              0x10000ULL",
        "#define T6041_VGIC_GICR_BASE              0x5100000000ULL",
        "#define T6041_VGIC_GICR_STRIDE            0x20000ULL",
        "#define T6041_VGIC_GICR_SIZE              (T6041_CPU_COUNT * T6041_VGIC_GICR_STRIDE)",
        "#define T6041_VGIC_GITS_BASE              0x5200000000ULL",
        "",
        "/* ==========================================================================",
        " * Core SoC Peripherals (AIC3, PMGR, Watchdog, UART)",
        " * ========================================================================== */",
        f"#define T6041_AIC3_BASE                   {u64_hex(core['aic']['base'])}",
        f"#define T6041_AIC3_SIZE                   {u64_hex(core['aic']['size'])}",
        f"#define T6041_AIC3_EVENT_OFFSET           {u64_hex(core['aic']['event_offset'])}",
        f"#define T6041_AIC3_EVENT_BASE             {u64_hex(core['aic']['event_base'])}",
        f"#define T6041_AIC3_EXTINT_OFFSET          {u64_hex(core['aic']['extint_base_offset'])}",
        f"#define T6041_AIC3_EXTINTRCFG_STRIDE      {u64_hex(core['aic']['extintrcfg_stride'])}",
        f"#define T6041_AIC3_TIMEBASE_BASE          {u64_hex(core['aic']['timebase']['base'])}",
        "",
        f"#define T6041_PMGR_BASE                   {u64_hex(core['pmgr']['pmgr_base'])}",
        f"#define T6041_PMGR_SIZE                   {u64_hex(core['pmgr']['pmgr_size'])}",
        f"#define T6041_PMGR1_BASE                  {u64_hex(core['pmgr']['pmgr1_base'])}",
        f"#define T6041_PMGR1_SIZE                  {u64_hex(core['pmgr']['pmgr1_size'])}",
        f"#define T6041_PMGR_CPU_START_OFFSET       {u64_hex(core['pmgr']['cpu_start_offset'])}",
        f"#define T6041_PMGR_CPU_START_BASE         {u64_hex(core['pmgr']['cpu_start_base'])}",
        "",
        f"#define T6041_WDT_BASE                    {u64_hex(core['watchdog']['base'])}",
        f"#define T6041_WDT_SIZE                    {u64_hex(core['watchdog']['size'])}",
        f"#define T6041_WDT_IRQ                     {u32_val(core['watchdog']['irq'])}",
        "",
        f"#define T6041_UART0_BASE                  {u64_hex(core['uart0']['base'])}",
        f"#define T6041_UART0_SIZE                  {u64_hex(core['uart0']['size'])}",
        f"#define T6041_UART0_IRQ                   {u32_val(core['uart0']['irq'])}",
        f"#define T6041_DOCKCHANNEL_UART_BASE       {u64_hex(core['dockchannel_uart']['regs'][0]['base'])}",
        f"#define T6041_DOCKCHANNEL_UART_SIZE       {u64_hex(core['dockchannel_uart']['regs'][0]['size'])}",
        f"#define T6041_DOCKCHANNEL_UART_IRQ        {u32_val(core['dockchannel_uart']['irqs'][0])}",
        "",
        "/* ==========================================================================",
        " * Internal Storage (ANS2 NVMe + ASC Mailbox + SARTv3)",
        " * ========================================================================== */",
        f"#define T6041_ANS_ASC_BASE                {u64_hex(ans['asc_base'])}",
        f"#define T6041_ANS_ASC_SIZE                {u64_hex(ans['asc_size'])}",
        f"#define T6041_ANS_MAILBOX_BASE            {u64_hex(ans['mailbox_base'])}",
        f"#define T6041_ANS_NVMMU_BASE              {u64_hex(ans['nvmmu_base'])}",
        f"#define T6041_ANS_NVMMU_SIZE              {u64_hex(ans['nvmmu_size'])}",
        f"#define T6041_ANS_NVME_BASE               {u64_hex(ans['nvme_base'])}",
        f"#define T6041_ANS_NVME_SIZE               {u64_hex(ans['nvme_size'])}",
        f"#define T6041_ANS_MAILBOX_IRQ_BASE        {u32_val(min(ans['mailbox_irqs']))}",
        f"#define T6041_ANS_NVME_IRQ                {u32_val(ans['nvme_irq'])}",
        f"#define T6041_SART_ANS_BASE               {u64_hex(sart['base'])}",
        f"#define T6041_SART_ANS_SIZE               {u64_hex(sart['size'])}",
        f"#define T6041_SART_ANS_VERSION            {u32_val(sart['sart_version'])}",
        "",
        "/* ==========================================================================",
        " * PCIe Root Complex 0 (apcie0: WLAN, Bluetooth, SDXC Reader)",
        " * ========================================================================== */",
        f"#define T6041_PCIE0_ECAM_BASE             {u64_hex(pcie0['ecam_base'])}",
        f"#define T6041_PCIE0_ECAM_SIZE             {u64_hex(pcie0['ecam_size'])}",
        f"#define T6041_PCIE0_BUS_MIN               {u32_val(pcie0['bus_range'][0])}",
        f"#define T6041_PCIE0_BUS_MAX               {u32_val(pcie0['bus_range'][1])}",
        f"#define T6041_PCIE0_RC_BASE               {u64_hex(pcie0['rc_base'])}",
        f"#define T6041_PCIE0_RC_SIZE               {u64_hex(pcie0['rc_size'])}",
        f"#define T6041_PCIE0_PHY_BASE              {u64_hex(pcie0['phy_base'])}",
        f"#define T6041_PCIE0_PHY_IP_BASE           {u64_hex(pcie0['phy_ip_base'])}",
        f"#define T6041_PCIE0_MSI_DOORBELL          {u64_hex(pcie0['msi_address'])}",
        f"#define T6041_PCIE0_MSI_AIC_BASE          {u32_val(pcie0['msi_vector_offset'])}",
        "#define T6041_PCIE0_MMIO32_BUS_BASE       0x80000000ULL",
        "#define T6041_PCIE0_MMIO32_HOST_BASE      0xB80000000ULL",
        "#define T6041_PCIE0_MMIO32_SIZE           0x40000000ULL",
        "#define T6041_PCIE0_MMIO32_TRANSLATION    0xB00000000ULL",
        "#define T6041_PCIE0_PREFETCH_BASE         0xBC0000000ULL",
        "#define T6041_PCIE0_PREFETCH_SIZE         0x20000000ULL",
        f"#define T6041_DART_APCIE0_BASE            {u64_hex(pcie0['darts'][0]['regs'][0]['base'])}",
        f"#define T6041_DART_APCIE0_SIZE            {u64_hex(pcie0['darts'][0]['regs'][0]['size'])}",
        f"#define T6041_DART_APCIE0_IRQ             {u32_val(pcie0['darts'][0]['irqs'][0])}",
        f"#define T6041_DART_APCIE1_BASE            {u64_hex(pcie0['darts'][1]['regs'][0]['base'])}",
        f"#define T6041_DART_APCIE1_SIZE            {u64_hex(pcie0['darts'][1]['regs'][0]['size'])}",
        f"#define T6041_DART_APCIE1_IRQ             {u32_val(pcie0['darts'][1]['irqs'][0])}",
        "",
        "/* ==========================================================================",
        " * USB4 / Thunderbolt 5 (apciec0..2, usb-drd0..2, dart-usb0..2, atc-phy0..3)",
        " * ========================================================================== */",
        "#define T6041_MAC16_5_NUM_APCIEC          3U",
        "#define T6041_MAC16_5_NUM_USB_DRD         3U",
    ]

    for c in apciec:
        i = c["index"]
        lines.extend([
            f"#define T6041_APCIEC{i}_ECAM_BASE            {u64_hex(c['ecam_base'])}",
            f"#define T6041_APCIEC{i}_ECAM_SIZE            {u64_hex(c['ecam_size'])}",
            f"#define T6041_APCIEC{i}_PREFETCH64_BASE      {u64_hex(c['ranges'][0]['host_addr'])}",
            f"#define T6041_APCIEC{i}_PREFETCH64_SIZE      {u64_hex(c['ranges'][0]['size'])}",
            f"#define T6041_APCIEC{i}_MMIO32_HOST_BASE     {u64_hex(c['ranges'][1]['host_addr'])}",
            f"#define T6041_APCIEC{i}_MMIO32_SIZE          {u64_hex(c['ranges'][1]['size'])}",
            f"#define T6041_DART_APCIEC{i}_BASE            {u64_hex(c['dart']['regs'][0]['base'])}",
            f"#define T6041_DART_APCIEC{i}_SIZE            {u64_hex(c['dart']['regs'][0]['size'])}",
            f"#define T6041_DART_APCIEC{i}_IRQ             {u32_val(c['dart']['irqs'][0])}",
            f"#define T6041_ACIO{i}_BASE                   {u64_hex(c['acio']['regs'][0]['base'])}",
            f"#define T6041_DART_ACIO{i}_BASE              {u64_hex(c['dart_acio']['regs'][0]['base'])}",
        ])

    lines.append("")
    for u in usb_ports:
        i = u["index"]
        if "usb_drd" in u:
            lines.extend([
                f"#define T6041_USB_DRD{i}_BASE                {u64_hex(u['usb_drd']['dwc3_base'])}",
                f"#define T6041_USB_DRD{i}_SIZE                {u64_hex(u['usb_drd']['dwc3_size'])}",
                f"#define T6041_USB_DRD{i}_IRQ_BASE            {u32_val(u['usb_drd']['irqs'][0])}",
            ])
        if "dart_usb" in u:
            lines.extend([
                f"#define T6041_DART_USB{i}_BASE               {u64_hex(u['dart_usb']['base'])}",
                f"#define T6041_DART_USB{i}_SIZE               {u64_hex(u['dart_usb']['size'])}",
                f"#define T6041_DART_USB{i}_BLK_BASE           {u64_hex(u['dart_usb']['blk_base'])}",
                f"#define T6041_DART_USB{i}_IRQ                {u32_val(u['dart_usb']['irqs'][0])}",
            ])
        if "atc_phy" in u:
            lines.append(f"#define T6041_ATC_PHY{i}_BASE                {u64_hex(u['atc_phy']['base'])}")

    lines.extend([
        "",
        "/* ==========================================================================",
        " * Display Subsystem (disp0/dcp + dispext0..3/dcpext0..3 + DARTs)",
        " * ========================================================================== */",
        f"#define T6041_DISP0_BASE                  {u64_hex(disp0['disp']['regs'][0]['base'])}",
        f"#define T6041_DISP0_SIZE                  {u64_hex(disp0['disp']['regs'][0]['size'])}",
        f"#define T6041_DCP0_BASE                   {u64_hex(disp0['dcp']['regs'][0]['base'])}",
        f"#define T6041_DCP0_SIZE                   {u64_hex(disp0['dcp']['regs'][0]['size'])}",
        f"#define T6041_DART_DISP0_BASE             {u64_hex(disp0['dart_disp']['regs'][0]['base'])}",
        f"#define T6041_DART_DISP0_SIZE             {u64_hex(disp0['dart_disp']['regs'][0]['size'])}",
        f"#define T6041_DART_DISP0_IRQ              {u32_val(disp0['dart_disp']['irqs'][0])}",
        f"#define T6041_DART_DCP0_BASE              {u64_hex(disp0['dart_dcp']['regs'][0]['base'])}",
        f"#define T6041_DART_DCP0_SIZE              {u64_hex(disp0['dart_dcp']['regs'][0]['size'])}",
    ])

    for i, ext in enumerate(dispexts):
        lines.extend([
            f"#define T6041_DISPEXT{i}_BASE               {u64_hex(ext['disp']['regs'][0]['base'])}",
            f"#define T6041_DISPEXT{i}_SIZE               {u64_hex(ext['disp']['regs'][0]['size'])}",
            f"#define T6041_DCPEXT{i}_BASE                {u64_hex(ext['dcp']['regs'][0]['base'])}",
            f"#define T6041_DART_DISPEXT{i}_BASE          {u64_hex(ext['dart_disp']['regs'][0]['base'])}",
            f"#define T6041_DART_DCPEXT{i}_BASE           {u64_hex(ext['dart_dcp']['regs'][0]['base'])}",
            f"#define T6041_DART_DISPEXT{i}_IRQ           {u32_val(ext['dart_disp']['irqs'][0])}",
        ])

    lines.extend([
        "",
        "/* ==========================================================================",
        " * GPU (Apple AGX G16X: sgx + gfx-asc)",
        " * ========================================================================== */",
        f"#define T6041_GPU_SGX_BASE                {u64_hex(gpu['sgx']['base'])}",
        f"#define T6041_GPU_SGX_SIZE                {u64_hex(gpu['sgx']['size'])}",
        f"#define T6041_GPU_SGX_AUX_BASE            {u64_hex(gpu['sgx']['regs'][1]['base'])}",
        f"#define T6041_GPU_SGX_AUX_SIZE            {u64_hex(gpu['sgx']['regs'][1]['size'])}",
        f"#define T6041_GPU_GFX_ASC_BASE            {u64_hex(gpu['gfx_asc']['regs'][0]['base'])}",
        f"#define T6041_GPU_GFX_ASC_SIZE            {u64_hex(gpu['gfx_asc']['regs'][0]['size'])}",
        f"#define T6041_GPU_SGX_IRQ_BASE            {u32_val(gpu['sgx']['irqs'][0])}",
        "",
        "/* ==========================================================================",
        " * Input Subsystem (DockChannel MTP + MTP ASC + DART)",
        " * ========================================================================== */",
        f"#define T6041_DOCKCHANNEL_MTP_BASE        {u64_hex(inp['dockchannel_mtp']['regs'][0]['base'])}",
        f"#define T6041_DOCKCHANNEL_MTP_SIZE        {u64_hex(inp['dockchannel_mtp']['regs'][0]['size'])}",
        f"#define T6041_DOCKCHANNEL_MTP_IRQ         {u32_val(inp['dockchannel_mtp']['irqs'][0])}",
        f"#define T6041_MTP_ASC_BASE                {u64_hex(inp['mtp']['regs'][0]['base'])}",
        f"#define T6041_MTP_ASC_SIZE                {u64_hex(inp['mtp']['regs'][0]['size'])}",
        f"#define T6041_MTP_IRQ_BASE                {u32_val(min(inp['mtp']['irqs']))}",
        f"#define T6041_DART_MTP_BASE               {u64_hex(inp['dart_mtp']['regs'][0]['base'])}",
        f"#define T6041_DART_MTP_SIZE               {u64_hex(inp['dart_mtp']['regs'][0]['size'])}",
        f"#define T6041_DART_MTP_IRQ                {u32_val(inp['dart_mtp']['irqs'][0])}",
        "",
        "/* ==========================================================================",
        " * Audio, SMC, Pinctrl, I2C",
        " * ========================================================================== */",
        f"#define T6041_ADMAC_BASE_NS_BASE          {u64_hex(audio['admac'][0]['regs'][0]['base'])}",
        f"#define T6041_ADMAC_BASE_NS_SIZE          {u64_hex(audio['admac'][0]['regs'][0]['size'])}",
        f"#define T6041_ADMAC_BASE_NS_IRQ           {u32_val(audio['admac'][0]['irqs'][0])}",
        f"#define T6041_ADMAC_LEAP_NS_BASE          {u64_hex(audio['admac'][1]['regs'][0]['base'])}",
        f"#define T6041_ADMAC_LEAP_NS_SIZE          {u64_hex(audio['admac'][1]['regs'][0]['size'])}",
        f"#define T6041_ADMAC_LEAP_NS_IRQ           {u32_val(audio['admac'][1]['irqs'][0])}",
        "",
        f"#define T6041_SMC_BASE                    {u64_hex(smc['base'])}",
        f"#define T6041_SMC_SIZE                    {u64_hex(smc['size'])}",
        f"#define T6041_SMC_MAILBOX_BASE            {u64_hex(smc['mailbox_base'])}",
        f"#define T6041_SMC_IRQ_BASE                {u32_val(min(smc['irqs']))}",
        "",
        f"#define T6041_PINCTRL_AP_BASE             {u64_hex(pin['ap']['regs'][0]['base'])}",
        f"#define T6041_PINCTRL_AP_SIZE             {u64_hex(pin['ap']['regs'][0]['size'])}",
        f"#define T6041_PINCTRL_AOP_BASE            {u64_hex(pin['aop']['regs'][0]['base'])}",
        f"#define T6041_PINCTRL_NUB_BASE            {u64_hex(pin['nub']['regs'][0]['base'])}",
        f"#define T6041_PINCTRL_SMC_BASE            {u64_hex(pin['smc']['regs'][0]['base'])}",
        "",
    ])

    for i2c in manifest["i2c"]:
        m = re.match(r"^i2c(\d+)@", i2c["node"])
        if m:
            idx = int(m.group(1))
            lines.append(f"#define T6041_I2C{idx}_BASE                    {u64_hex(i2c['regs'][0]['base'])}")
            lines.append(f"#define T6041_I2C{idx}_IRQ                     {u32_val(i2c['irqs'][0])}")

    lines.extend([
        "",
        "/* ==========================================================================",
        " * Network & PCIe0 Live Endpoints (WLAN, Bluetooth, SDXC Reader)",
        " * ========================================================================== */",
        "#define T6041_WLAN_PCI_VENDOR_ID          0x14E4U",
        "#define T6041_WLAN_PCI_DEVICE_ID          0x4434U  /* Broadcom BCM4387 */",
        "#define T6041_WLAN_BAR0_BASE              0xB83000000ULL",
        "#define T6041_WLAN_BAR0_SIZE              0x10000ULL",
        "#define T6041_WLAN_BAR2_BASE              0xB82000000ULL",
        "#define T6041_WLAN_BAR2_SIZE              0x1000000ULL",
        "#define T6041_BT_PCI_VENDOR_ID            0x14E4U",
        "#define T6041_BT_PCI_DEVICE_ID            0x5F72U  /* Broadcom BCM4387 BT */",
        "#define T6041_BT_BAR0_BASE                0xB83010000ULL",
        "#define T6041_BT_BAR0_SIZE                0x8000ULL",
        "#define T6041_BT_BAR2_BASE                0xB81000000ULL",
        "#define T6041_BT_BAR2_SIZE                0x1000000ULL",
        "#define T6041_SDREADER_PCI_VENDOR_ID      0x17A0U",
        "#define T6041_SDREADER_PCI_DEVICE_ID      0x9755U  /* Genesys GL9755 */",
        "#define T6041_SDREADER_BAR0_BASE          0xB80000000ULL",
        "#define T6041_SDREADER_BAR0_SIZE          0x1000ULL",
        "",
        "/* Audio I2C codecs & speaker amps (6x TI SN012776 + Cirrus CS42L84) */",
        "#define T6041_AUDIO_CODEC_CS42L84_I2C_BUS 2U",
        "#define T6041_AUDIO_CODEC_CS42L84_ADDR    0x4BU",
        "#define T6041_AUDIO_AMP_SN012776_COUNT    6U",
        "",
        "/* ==========================================================================",
        " * Static Topology Descriptor Structs & Compile-Time Invariants (C11)",
        " * ========================================================================== */",
        "typedef struct {",
        "    uint64_t base;",
        "    uint64_t size;",
        "} t6041_mmio_region_t;",
        "",
        "typedef struct {",
        "    uint32_t cluster_id;",
        "    uint32_t core_count;",
        "    uint32_t efficiency_class;",
        "    uint64_t l2_cache_bytes;",
        "} t6041_cluster_desc_t;",
        "",
        "_Static_assert(T6041_E_CORE_COUNT + T6041_P_CORE_COUNT == T6041_CPU_COUNT,",
        "               \"T6041 E+P core count mismatch\");",
        "_Static_assert(T6041_CLUSTER0_CORE_COUNT + T6041_CLUSTER1_CORE_COUNT +",
        "               T6041_CLUSTER2_CORE_COUNT == T6041_CPU_COUNT,",
        "               \"T6041 cluster core sum mismatch\");",
        "_Static_assert(T6041_AIC3_BASE + T6041_AIC3_EVENT_OFFSET == T6041_AIC3_EVENT_BASE,",
        "               \"T6041 AIC3 event block offset mismatch\");",
        "_Static_assert(T6041_PCIE0_MMIO32_BUS_BASE + T6041_PCIE0_MMIO32_TRANSLATION ==",
        "               T6041_PCIE0_MMIO32_HOST_BASE,",
        "               \"T6041 PCIe0 32-bit window translation mismatch\");",
        "",
        "#endif /* T6041_MAC16_5_H_ */",
        "",
    ])
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--input",
        default="/Volumes/w11-dev/cache/mac16_5_iodt_raw.txt",
        help="Path to raw ioreg -p IODeviceTree -l dump",
    )
    parser.add_argument(
        "--json",
        default=str(Path(__file__).resolve().parent / "t6041_mac16_5.json"),
        help="Output path for structured JSON manifest",
    )
    parser.add_argument(
        "--header",
        default=str(Path(__file__).resolve().parent / "t6041_mac16_5.h"),
        help="Output path for freestanding C11 header",
    )
    parser.add_argument(
        "--validate",
        action="store_true",
        help="Run IODeviceMemory + docs/t604x.md cross-validation checks",
    )
    args = parser.parse_args()

    tree = parse_iodt_file(args.input)
    manifest = extract_manifest(tree, args.input)

    if args.validate:
        errors = validate_manifest(manifest)
        if errors:
            for e in errors:
                print(f"[FAIL] {e}", file=sys.stderr)
            return 1

    clean = strip_internal(manifest)
    os.makedirs(os.path.dirname(os.path.abspath(args.json)), exist_ok=True)
    with open(args.json, "w", encoding="utf-8") as jf:
        json.dump(clean, jf, indent=2)
        jf.write("\n")
    print(f"[OK] Wrote {args.json}")

    if args.header:
        hdr = generate_c_header(manifest)
        os.makedirs(os.path.dirname(os.path.abspath(args.header)), exist_ok=True)
        with open(args.header, "w", encoding="utf-8") as hf:
            hf.write(hdr)
        print(f"[OK] Wrote {args.header}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
