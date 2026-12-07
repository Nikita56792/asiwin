#!/usr/bin/env python3
"""Reusable Apple Device Tree (ADT) binary parser for Apple Silicon hardware bring-up.

Parses live binary ADT dumps (e.g. `mac14_2_adt_live.bin` captured via m1n1) using
m1n1's `m1n1.adt.load_adt`, translates all MMIO `reg` entries through ancestor
`ranges` tables, decodes CPUs, AIC, PMGR, Watchdog, UART, ANS2/NVMe/SART, PCIe
(`apcie` + ports + WLAN/BT), USB4/Thunderbolt (`apciec`, `usb-drd`, `dart-usb`,
`atc-phy`, `acio`, I2C ACE/CD3217 `hpmBusManager`), Display/DCP, AGX GPU, Input
(DockChannel MTP + keyboard/trackpad, SPI, SPMI), Audio (ADMAC, MCA, I2C codecs
& speaker amps), SMC, Pinctrl, and every DART IOMMU instance.

Zero PII: serial numbers, MLB serials, MAC addresses, UUIDs, UDIDs, ECIDs,
syscfg, NVRAM blobs, crypto keys, and nonces are never extracted and are actively
verified absent from all emitted JSON and C header outputs.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import struct
import sys
from pathlib import Path
from typing import Any


# ---------------------------------------------------------------------------
# m1n1.adt loader helper
# ---------------------------------------------------------------------------

DEFAULT_M1N1_PROXYCLIENT = "/Volumes/w11-dev/m1n1/asahi-m1n1/proxyclient"


def import_load_adt(m1n1_proxyclient: str | None = None):
    candidates = []
    if m1n1_proxyclient:
        candidates.append(m1n1_proxyclient)
    env_path = os.environ.get("M1N1_PROXYCLIENT")
    if env_path:
        candidates.append(env_path)
    candidates.append(DEFAULT_M1N1_PROXYCLIENT)

    for p in candidates:
        if p and os.path.isdir(p) and p not in sys.path:
            sys.path.insert(0, p)

    from m1n1.adt import load_adt  # type: ignore[import-not-found]
    return load_adt


# ---------------------------------------------------------------------------
# PII scrubbing & verification definitions
# ---------------------------------------------------------------------------

PII_KEY_SUBSTRINGS = (
    "serial",
    "mac-address",
    "mac_address",
    "unique-chip-id",
    "unique-device-id",
    "ecid",
    "udid",
    "uuid",
    "mlb",
    "syscfg",
    "nvram-raw",
    "nvram-proxy",
    "random-seed",
    "aes-key",
    "boot-nonce",
    "boot-manifest-hash",
    "auth-blob",
)

UUID_RE = re.compile(
    r"\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\b"
)
MAC_COLON_RE = re.compile(
    r"\b(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}\b"
)


# ---------------------------------------------------------------------------
# SoC static architectural metadata (non-ADT architectural constants)
# ---------------------------------------------------------------------------

SOC_META: dict[int, dict[str, Any]] = {
    0x8112: {
        "soc": "T8112",
        "marketing_default": "MacBook Air (13-inch, M2)",
        "pa_bits": 36,
        "vgic_key": "vgic_hypervisor_36bit",
        "vgic": {
            "gicd_base": "0xf00000000",
            "gicd_size": "0x10000",
            "gicr_base": "0xf10000000",
            "gicr_stride": "0x20000",
            "gits_base": "0xf20000000",
            "note": "Chosen by m1n1 hypervisor for 36-bit PA SoCs",
        },
        "e_dts": "apple,blizzard",
        "p_dts": "apple,avalanche",
        "e_midr_part": "0x32",
        "p_midr_part": "0x33",
        "e_l1i": 131072,
        "e_l1d": 65536,
        "p_l1i": 196608,
        "p_l1d": 131072,
        "aic_version": 2,
        "aic_dts": "apple,t8112-aic2",
        "pmgr_cpu_start_offset": 0x34000,
        "nvme_dts": "apple,t8112-nvme-ans2",
        "sart_dts": "apple,t8112-sart",
        "gpu_arch": "AGX G14G (M2)",
        "gpu_core_mask_offset": "0xd01500",
        "gpu_max_cores": 10,
        "apcie_shared_regs": 6,
        "apcie_port_regs": 5,
    },
    0x8103: {
        "soc": "T8103",
        "marketing_default": "Apple M1 Mac",
        "pa_bits": 36,
        "vgic_key": "vgic_hypervisor_36bit",
        "vgic": {
            "gicd_base": "0xf00000000",
            "gicd_size": "0x10000",
            "gicr_base": "0xf10000000",
            "gicr_stride": "0x20000",
            "gits_base": "0xf20000000",
            "note": "Chosen by m1n1 hypervisor for 36-bit PA SoCs",
        },
        "e_dts": "apple,icestorm",
        "p_dts": "apple,firestorm",
        "e_midr_part": "0x22",
        "p_midr_part": "0x23",
        "e_l1i": 131072,
        "e_l1d": 65536,
        "p_l1i": 196608,
        "p_l1d": 131072,
        "aic_version": 1,
        "aic_dts": "apple,aic",
        "pmgr_cpu_start_offset": 0x54000,
        "nvme_dts": "apple,t8103-nvme-ans2",
        "sart_dts": "apple,t8103-sart",
        "gpu_arch": "AGX G13G (M1)",
        "gpu_core_mask_offset": "0xd01500",
        "gpu_max_cores": 8,
        "apcie_shared_regs": 6,
        "apcie_port_regs": 5,
    },
    0x6041: {
        "soc": "T6041",
        "marketing_default": "MacBook Pro (16-inch, M4 Max)",
        "pa_bits": 42,
        "vgic_key": "vgic_hypervisor_42bit",
        "vgic": {
            "gicd_base": "0x5000000000",
            "gicd_size": "0x10000",
            "gicr_base": "0x5100000000",
            "gicr_stride": "0x20000",
            "gits_base": "0x5200000000",
            "note": "Chosen by m1n1 hypervisor for >36-bit PA SoCs",
        },
        "e_dts": "apple,brava-e",
        "p_dts": "apple,brava-p",
        "e_midr_part": "0x58",
        "p_midr_part": "0x59",
        "e_l1i": 131072,
        "e_l1d": 65536,
        "p_l1i": 196608,
        "p_l1d": 131072,
        "aic_version": 3,
        "aic_dts": "apple,t6041-aic3",
        "pmgr_cpu_start_offset": 0x88000,
        "nvme_dts": "apple,t6041-nvme-ans2",
        "sart_dts": "apple,t6041-sart",
        "gpu_arch": "AGX G16X (M4 Max)",
        "gpu_core_mask_offset": None,
        "gpu_max_cores": 40,
        "apcie_shared_regs": 7,
        "apcie_port_regs": 7,
    },
}

MODEL_MARKETING_NAMES: dict[str, str] = {
    "Mac14,2": "MacBook Air (13-inch, M2)",
    "Mac14,3": "Mac mini (M2)",
    "Mac14,7": "MacBook Pro (13-inch, M2)",
    "Mac14,15": "MacBook Air (15-inch, M2)",
    "Mac16,5": "MacBook Pro (16-inch, M4 Max)",
}


# ---------------------------------------------------------------------------
# Low-level ADTNode property helpers
# ---------------------------------------------------------------------------

def prop_str(node: Any, key: str) -> str | None:
    v = node.getprop(key)
    if v is None:
        return None
    if isinstance(v, bytes):
        return v.split(b"\x00", 1)[0].decode("ascii", errors="replace")
    if isinstance(v, list):
        return str(v[0]) if v else None
    return str(v)


def prop_str_list(node: Any, key: str) -> list[str]:
    v = node.getprop(key)
    if v is None:
        return []
    if isinstance(v, bytes):
        return [p.decode("ascii", errors="replace") for p in v.split(b"\x00") if p]
    if isinstance(v, list):
        return [str(x) for x in v]
    return [str(v)]


def prop_int(node: Any, key: str) -> int | None:
    v = node.getprop(key)
    if v is None:
        return None
    if isinstance(v, int):
        return int(v)
    if isinstance(v, bytes):
        if len(v) >= 8:
            return struct.unpack_from("<Q", v, 0)[0]
        if len(v) >= 4:
            return struct.unpack_from("<I", v, 0)[0]
    if isinstance(v, list) and v and isinstance(v[0], int):
        return int(v[0])
    return None


def prop_u32_list(node: Any, key: str) -> list[int]:
    v = node.getprop(key)
    if v is None:
        return []
    if isinstance(v, int):
        # m1n1 parses 8-byte unknown props as Int64ul; split if key is known u32 pair
        if key == "bus-range":
            return [int(v & 0xFFFFFFFF), int((v >> 32) & 0xFFFFFFFF)]
        return [int(v)]
    if isinstance(v, bytes):
        cnt = len(v) // 4
        return list(struct.unpack_from(f"<{cnt}I", v, 0)) if cnt else []
    if isinstance(v, list):
        out: list[int] = []
        for item in v:
            if isinstance(item, int):
                out.append(int(item))
        return out
    return []


def prop_u64_pair(node: Any, key: str) -> dict[str, str] | None:
    v = node.getprop(key)
    if v is None:
        return None
    if isinstance(v, bytes) and len(v) >= 16:
        a, s = struct.unpack_from("<QQ", v, 0)
        return {"base": hex(a), "size": hex(s)}
    if isinstance(v, list) and len(v) >= 2 and all(isinstance(x, int) for x in v[:2]):
        return {"base": hex(int(v[0])), "size": hex(int(v[1]))}
    return None


def find_child(parent: Any, name: str) -> Any | None:
    for ch in parent:
        if ch.name == name:
            return ch
    return None


def find_child_any(parent: Any, names: tuple[str, ...]) -> Any | None:
    for name in names:
        ch = find_child(parent, name)
        if ch is not None:
            return ch
    return None


def decode_regs(node: Any) -> list[dict[str, Any]]:
    """Decode every MMIO `reg` entry on `node` via m1n1 `get_reg()`."""
    reg = node.getprop("reg")
    if not isinstance(reg, list):
        return []
    out: list[dict[str, Any]] = []
    for idx, r in enumerate(reg):
        if not hasattr(r, "addr") or not hasattr(r, "size"):
            continue
        raw_addr = int(r.addr)
        phys_addr, size = node.get_reg(idx)
        phys_addr = int(phys_addr)
        size = int(size)
        out.append({
            "index": idx,
            "raw_addr": hex(raw_addr),
            "base": hex(phys_addr),
            "size": hex(size),
            "_base": phys_addr,
            "_size": size,
            "_raw_addr": raw_addr,
        })
    return out


def decode_pcie_ranges(pcie_node: Any) -> list[dict[str, Any]]:
    """Decode Apple PCIe ranges: (flags: u32, bus_lo: u32, bus_hi: u32, host: u64, size: u64)."""
    ranges = pcie_node.getprop("ranges")
    if not isinstance(ranges, list):
        return []
    out: list[dict[str, Any]] = []
    for r in ranges:
        ba = getattr(r, "bus_addr", None)
        if not isinstance(ba, list) or len(ba) != 3:
            continue
        flags = int(ba[0])
        bus_addr = int(ba[1]) | (int(ba[2]) << 32)
        host_addr = int(r.parent_addr)
        size = int(r.size)
        space_code = (flags >> 24) & 0x3
        prefetchable = bool((flags >> 30) & 0x1)
        space_name = {0: "config", 1: "io", 2: "mmio32", 3: "mmio64"}.get(
            space_code, f"space_{space_code}"
        )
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


def summarize_device(node: Any) -> dict[str, Any]:
    return {
        "node": node.name,
        "compatible": prop_str_list(node, "compatible"),
        "regs": decode_regs(node),
        "irqs": prop_u32_list(node, "interrupts"),
    }


def summarize_dart(node: Any) -> dict[str, Any]:
    d = summarize_device(node)
    mappers = []
    for ch in node:
        sid = prop_int(ch, "reg")
        mappers.append({
            "node": ch.name,
            "sid": sid,
            "compatible": prop_str_list(ch, "compatible"),
        })
    d["mappers"] = [m["node"] for m in mappers]
    d["mapper_details"] = mappers
    d["sid_count"] = prop_int(node, "sid-count")
    vm_base = prop_int(node, "vm-base")
    vm_size = prop_int(node, "vm-size")
    if vm_base is not None:
        d["vm_base"] = hex(vm_base)
    if vm_size is not None:
        d["vm_size"] = hex(vm_size)
    return d


def decode_i2c_slave_addr(node: Any) -> int | None:
    """Decode 7-bit I2C slave address from Apple ADT `reg` property."""
    r = node.getprop("reg")
    if isinstance(r, int):
        return int(r & 0xFF)
    if isinstance(r, list) and r and isinstance(r[0], int):
        return int(r[0] & 0xFF)
    if isinstance(r, bytes) and len(r) >= 4:
        return struct.unpack_from("<I", r, 0)[0] & 0xFF
    return None


def strip_internal(obj: Any) -> Any:
    """Recursively remove internal `_`-prefixed numeric keys and scrub any PII keys."""
    if isinstance(obj, dict):
        out: dict[str, Any] = {}
        for k, v in obj.items():
            if k.startswith("_"):
                continue
            kl = k.lower()
            if any(bad in kl for bad in PII_KEY_SUBSTRINGS):
                continue
            out[k] = strip_internal(v)
        return out
    if isinstance(obj, list):
        return [strip_internal(v) for v in obj]
    return obj


# ---------------------------------------------------------------------------
# High-level ADT -> Hardware Manifest Extractor
# ---------------------------------------------------------------------------

def extract_manifest(adt: Any, source_path: str) -> dict[str, Any]:
    chosen = adt["/chosen"]
    cpus_node = adt["/cpus"]
    arm_io = adt["/arm-io"]

    chip_id = prop_int(chosen, "chip-id") or 0
    meta = SOC_META.get(chip_id, SOC_META[0x8112])

    model = prop_str(adt, "model") or "Unknown"
    dram_base = prop_int(chosen, "dram-base") or 0
    dram_size = prop_int(chosen, "dram-size") or 0

    # Root clock-frequency may be 0 in live ADT; fall back to cpu0 timebase-frequency
    ref_clk = prop_int(adt, "clock-frequency") or 0
    if ref_clk == 0:
        cpu0 = find_child(cpus_node, "cpu0")
        if cpu0 is not None:
            ref_clk = (
                prop_int(cpu0, "timebase-frequency")
                or prop_int(cpu0, "clock-frequency")
                or 24_000_000
            )

    vram_node = find_child(adt, "vram")
    pram_node = find_child(adt, "pram")
    vram_regs = decode_regs(vram_node) if vram_node is not None else []
    pram_regs = decode_regs(pram_node) if pram_node is not None else []

    # CPUs & cluster topology
    cpu_list: list[dict[str, Any]] = []
    clusters_map: dict[int, dict[str, Any]] = {}
    for cn in cpus_node:
        if not cn.name.startswith("cpu"):
            continue
        cpu_id = prop_int(cn, "cpu-id")
        cluster_id = prop_int(cn, "cluster-id")
        cluster_core_id = prop_int(cn, "cluster-core-id")
        die_id = prop_int(cn, "die-id") or 0
        ctype = prop_str(cn, "cluster-type") or "?"
        adt_reg = prop_int(cn, "reg")
        if adt_reg is None:
            continue
        if cluster_core_id is None:
            cluster_core_id = adt_reg & 0xFF
        # Architectural MPIDR_EL1 on Apple Silicon:
        #   Aff0 = core within cluster (bits 7:0)
        #   Aff1 = cluster id (bits 15:8)
        #   Aff2 = 1 for P-cores (BIT(16)), 0 for E-cores
        mpidr = (0x10000 if ctype == "P" else 0) | (adt_reg & 0xFFFF)
        l2_size = prop_int(cn, "l2-cache-size") or 0
        irqs = prop_u32_list(cn, "interrupts")
        dts_compat = meta["e_dts"] if ctype == "E" else meta["p_dts"]
        midr_part = meta["e_midr_part"] if ctype == "E" else meta["p_midr_part"]

        cpu_entry = {
            "cpu_id": cpu_id,
            "name": f"{cn.name}@{adt_reg:x}",
            "die_id": die_id,
            "cluster_id": cluster_id,
            "cluster_core_id": cluster_core_id,
            "cluster_type": ctype,
            "efficiency_class": 0 if ctype == "E" else 1,
            "adt_reg": hex(adt_reg),
            "mpidr": hex(mpidr),
            "_mpidr": mpidr,
            "adt_compatible": prop_str_list(cn, "compatible"),
            "dts_compatible": dts_compat,
            "midr_part": midr_part,
            "irq": irqs[0] if irqs else None,
            "l2_cache_bytes": l2_size,
            "cpu_impl_reg": prop_u64_pair(cn, "cpu-impl-reg"),
            "acc_impl_reg": prop_u64_pair(cn, "acc-impl-reg"),
            "cpm_impl_reg": prop_u64_pair(cn, "cpm-impl-reg"),
            "coresight_reg": prop_u64_pair(cn, "coresight-reg"),
        }
        cpu_list.append(cpu_entry)

        if cluster_id is not None:
            if cluster_id not in clusters_map:
                clusters_map[cluster_id] = {
                    "cluster_id": cluster_id,
                    "type": ctype,
                    "efficiency_class": 0 if ctype == "E" else 1,
                    "dts_compatible": dts_compat,
                    "midr_part": midr_part,
                    "l2_cache_bytes": l2_size,
                    "l2_cache_mb": l2_size // (1024 * 1024),
                    "l1i_cache_bytes_arch": meta["e_l1i"] if ctype == "E" else meta["p_l1i"],
                    "l1d_cache_bytes_arch": meta["e_l1d"] if ctype == "E" else meta["p_l1d"],
                    "cores": [],
                    "mpidrs": [],
                }
            clusters_map[cluster_id]["cores"].append(cpu_id)
            clusters_map[cluster_id]["mpidrs"].append(hex(mpidr))

    cpu_list.sort(key=lambda c: c["cpu_id"] if c["cpu_id"] is not None else 0)
    clusters = [clusters_map[k] for k in sorted(clusters_map)]
    for cl in clusters:
        cl["core_count"] = len(cl["cores"])

    max_cpus = prop_int(cpus_node, "max_cpus") or len(cpu_list)
    cluster_count = prop_int(cpus_node, "cpu-cluster-count") or len(clusters)
    e_cores = prop_int(cpus_node, "e-core-count") or sum(1 for c in cpu_list if c["cluster_type"] == "E")
    p_cores = prop_int(cpus_node, "p-core-count") or sum(1 for c in cpu_list if c["cluster_type"] == "P")
    layout_parts = " + ".join(f"{cl['core_count']}{cl['type']}" for cl in clusters)

    cpu_topology = {
        "max_cpus": max_cpus,
        "cluster_count": cluster_count,
        "e_core_count": e_cores,
        "p_core_count": p_cores,
        "layout_summary": f"{layout_parts} ({max_cpus} cores, {cluster_count} clusters)",
        "clusters": clusters,
        "cpus": cpu_list,
    }

    vgic_block = dict(meta["vgic"])
    vgic_block["gicr_total_size"] = hex(max_cpus * int(vgic_block["gicr_stride"], 16))

    platform: dict[str, Any] = {
        "model": model,
        "target_type": prop_str(adt, "target-type"),
        "target_sub_type": prop_str(adt, "target-sub-type"),
        "platform_name": prop_str(adt, "platform-name"),
        "marketing_name": MODEL_MARKETING_NAMES.get(model, meta["marketing_default"]),
        "soc": meta["soc"],
        "chip_id": hex(chip_id),
        "board_id": hex(prop_int(chosen, "board-id") or 0),
        "soc_generation": prop_str(arm_io, "soc-generation"),
        "chip_revision": hex(prop_int(arm_io, "chip-revision") or 0),
        "fuse_revision": hex(prop_int(arm_io, "fuse-revision") or 0),
        "die_count": prop_int(arm_io, "die-count") or 1,
        "pa_bits": meta["pa_bits"],
        "ref_clock_hz": ref_clk,
        "dram": {
            "base": hex(dram_base),
            "size": hex(dram_size),
            "size_gb": dram_size // (1024 ** 3),
            "type": prop_str(chosen, "dram-type"),
            "ecc": bool(prop_int(chosen, "dram-ecc") or 0),
            "_base": dram_base,
            "_size": dram_size,
        },
        "vram_framebuffer": vram_regs[0] if vram_regs else None,
        "pram": pram_regs[0] if pram_regs else None,
        meta["vgic_key"]: vgic_block,
        "firmware_version": prop_str(chosen, "system-firmware-version"),
    }

    # arm-io ranges
    arm_io_ranges = []
    for r in arm_io.getprop("ranges") or []:
        arm_io_ranges.append({
            "child_addr": hex(int(r.bus_addr)),
            "parent_addr": hex(int(r.parent_addr)),
            "size": hex(int(r.size)),
            "_child_addr": int(r.bus_addr),
            "_parent_addr": int(r.parent_addr),
            "_size": int(r.size),
        })

    def req_arm_io(name: str) -> Any:
        n = find_child(arm_io, name)
        if n is None:
            raise RuntimeError(f"Required /arm-io/{name} node not found")
        return n

    # -----------------------------------------------------------------------
    # Core peripherals: AIC2/3, PMGR, Watchdog, UART0, DockChannel UART
    # -----------------------------------------------------------------------
    aic_node = req_arm_io("aic")
    aic_regs = decode_regs(aic_node)
    aic_base = aic_regs[0]["_base"]
    aic_size = aic_regs[0]["_size"]
    aic_iack_off = prop_int(aic_node, "aic-iack-offset") or 0
    aic_info: dict[str, Any] = {
        "node": aic_node.name,
        "version": meta["aic_version"],
        "compatible": prop_str_list(aic_node, "compatible"),
        "dts_compatible": meta["aic_dts"],
        "base": hex(aic_base),
        "size": hex(aic_size),
        "event_offset": hex(aic_iack_off),
        "event_base": hex(aic_base + aic_iack_off),
        "irq_cfg_offset": "0x2000" if meta["aic_version"] == 2 else hex(prop_int(aic_node, "extint-baseaddress") or 0x10000),
        "cap0_offset": hex(prop_int(aic_node, "cap0-offset") or 0x4),
        "maxnumirq_offset": hex(prop_int(aic_node, "maxnumirq-offset") or 0xC),
        "main_cpus": prop_int(aic_node, "#main-cpus"),
        "shared_timestamps": prop_int(aic_node, "#shared-timestamps"),
        "_base": aic_base,
        "_size": aic_size,
        "_event_base": aic_base + aic_iack_off,
    }
    aic_tb_node = find_child(arm_io, "aic-timebase")
    if aic_tb_node is not None:
        tb_regs = decode_regs(aic_tb_node)
        aic_info["timebase"] = tb_regs[0] if tb_regs else None

    pmgr_node = req_arm_io("pmgr")
    pmgr_regs = decode_regs(pmgr_node)
    cpu_start_off = prop_int(pmgr_node, "misc-cores-offset") or meta["pmgr_cpu_start_offset"]
    pmgr_info = {
        "node": pmgr_node.name,
        "compatible": prop_str_list(pmgr_node, "compatible"),
        "pmgr1_base": pmgr_regs[0]["base"],
        "pmgr1_size": pmgr_regs[0]["size"],
        "mini_pmgr_base": pmgr_regs[1]["base"] if len(pmgr_regs) > 1 else None,
        "mini_pmgr_size": pmgr_regs[1]["size"] if len(pmgr_regs) > 1 else None,
        "pmgr_base": pmgr_regs[2]["base"] if len(pmgr_regs) > 2 else pmgr_regs[0]["base"],
        "pmgr_size": pmgr_regs[2]["size"] if len(pmgr_regs) > 2 else pmgr_regs[0]["size"],
        "cpu_start_offset": hex(cpu_start_off),
        "cpu_start_base": hex(pmgr_regs[0]["_base"] + cpu_start_off),
        "irqs": prop_u32_list(pmgr_node, "interrupts"),
        "reg_count": len(pmgr_regs),
        "primary_regs": pmgr_regs[:6],
        "_pmgr_base": pmgr_regs[2]["_base"] if len(pmgr_regs) > 2 else pmgr_regs[0]["_base"],
        "_pmgr1_base": pmgr_regs[0]["_base"],
        "_cpu_start_base": pmgr_regs[0]["_base"] + cpu_start_off,
    }

    wdt_node = req_arm_io("wdt")
    wdt_regs = decode_regs(wdt_node)
    wdt_irqs = prop_u32_list(wdt_node, "interrupts")
    wdt_info = {
        "node": wdt_node.name,
        "compatible": prop_str_list(wdt_node, "compatible"),
        "base": wdt_regs[0]["base"],
        "size": wdt_regs[0]["size"],
        "irq": wdt_irqs[0] if wdt_irqs else None,
        "irqs": wdt_irqs,
        "regs": wdt_regs,
        "_base": wdt_regs[0]["_base"],
        "_irq": wdt_irqs[0] if wdt_irqs else None,
    }

    uart0_node = req_arm_io("uart0")
    uart0_regs = decode_regs(uart0_node)
    uart0_irqs = prop_u32_list(uart0_node, "interrupts")
    uart0_info = {
        "node": uart0_node.name,
        "compatible": prop_str_list(uart0_node, "compatible"),
        "dts_compatible": "apple,s5l-uart",
        "base": uart0_regs[0]["base"],
        "size": uart0_regs[0]["size"],
        "irq": uart0_irqs[0] if uart0_irqs else None,
        "_base": uart0_regs[0]["_base"],
        "_size": uart0_regs[0]["_size"],
        "_irq": uart0_irqs[0] if uart0_irqs else None,
    }

    dcuart_node = find_child(arm_io, "dockchannel-uart")
    dcuart_info = summarize_device(dcuart_node) if dcuart_node is not None else None

    # -----------------------------------------------------------------------
    # Internal Storage: ANS2 NVMe + ASC Mailbox + SARTv3
    # -----------------------------------------------------------------------
    ans_node = req_arm_io("ans")
    ans_regs = decode_regs(ans_node)
    ans_irqs = prop_u32_list(ans_node, "interrupts")
    nvme_secure_bar = "nvme-secure-bar" in ans_node._properties
    nvme_reg_idx = 9 if (nvme_secure_bar and len(ans_regs) > 9) else 3
    sart_node = req_arm_io("sart-ans")
    sart_regs = decode_regs(sart_node)

    storage = {
        "ans": {
            "node": ans_node.name,
            "compatible": prop_str_list(ans_node, "compatible"),
            "dts_compatible": meta["nvme_dts"],
            "nvme_layout": "NVME_T8132" if nvme_secure_bar else "NVME_T8103",
            "controller_reg_index": nvme_reg_idx,
            "asc_base": ans_regs[0]["base"],
            "asc_size": ans_regs[0]["size"],
            "mailbox_base": hex(ans_regs[0]["_base"] + 0x8000),
            "nvmmu_base": ans_regs[3]["base"],
            "nvmmu_size": ans_regs[3]["size"],
            "nvme_base": ans_regs[nvme_reg_idx]["base"],
            "nvme_size": ans_regs[nvme_reg_idx]["size"],
            "nvme_secure_bar": nvme_secure_bar,
            "mailbox_irqs": ans_irqs[:4],
            "nvme_irq": ans_irqs[4] if len(ans_irqs) > 4 else None,
            "regs": ans_regs,
            "_asc_base": ans_regs[0]["_base"],
            "_mailbox_base": ans_regs[0]["_base"] + 0x8000,
            "_nvmmu_base": ans_regs[3]["_base"],
            "_nvme_base": ans_regs[nvme_reg_idx]["_base"],
            "_nvme_irq": ans_irqs[4] if len(ans_irqs) > 4 else None,
        },
        "sart": {
            "node": sart_node.name,
            "compatible": prop_str_list(sart_node, "compatible"),
            "dts_compatible": meta["sart_dts"],
            "sart_version": prop_int(sart_node, "sart-version"),
            "base": sart_regs[0]["base"],
            "size": sart_regs[0]["size"],
            "regs": sart_regs,
            "_base": sart_regs[0]["_base"],
        },
    }

    # -----------------------------------------------------------------------
    # PCIe Root Complex (apcie / apcie0) + Ports + DARTs + Wi-Fi/BT endpoints
    # -----------------------------------------------------------------------
    apcie_node = find_child_any(arm_io, ("apcie", "apcie0"))
    if apcie_node is None:
        raise RuntimeError("PCIe root complex node (apcie/apcie0) not found")
    apcie_regs = decode_regs(apcie_node)
    apcie_bus_range = prop_u32_list(apcie_node, "bus-range")
    apcie_ranges = decode_pcie_ranges(apcie_node)
    num_ports = prop_int(apcie_node, "#ports") or 4

    shared_n = meta["apcie_shared_regs"]
    port_n = meta["apcie_port_regs"]
    apcie_ports = []
    for p in range(num_ports):
        base_idx = shared_n + p * port_n
        if base_idx + port_n - 1 < len(apcie_regs):
            port_entry: dict[str, Any] = {
                "port": p,
                "config_base": apcie_regs[base_idx]["base"],
                "config_size": apcie_regs[base_idx]["size"],
                "ltssm_base": apcie_regs[base_idx + 1]["base"],
                "ltssm_size": apcie_regs[base_idx + 1]["size"],
                "phy_base": apcie_regs[base_idx + 2]["base"],
                "phy_size": apcie_regs[base_idx + 2]["size"],
                "phy_ip_base": apcie_regs[base_idx + 3]["base"],
                "phy_ip_size": apcie_regs[base_idx + 3]["size"],
            }
            if port_n >= 5:
                port_entry["aux_base"] = apcie_regs[base_idx + 4]["base"]
                port_entry["aux_size"] = apcie_regs[base_idx + 4]["size"]
            apcie_ports.append(port_entry)

    pcie0_endpoints = []
    for br in apcie_node:
        if not br.name.startswith("pci-bridge"):
            continue
        br_port = prop_int(br, "apcie-port")
        br_msi_base = prop_int(br, "msi-vector-base")
        br_msi_count = prop_int(br, "#msi-vectors")
        br_max_speed = prop_int(br, "maximum-link-speed")
        for ep in br:
            pcie0_endpoints.append({
                "bridge": br.name,
                "apcie_port": br_port,
                "bridge_msi_vector_base": br_msi_base,
                "bridge_msi_vectors": br_msi_count,
                "bridge_max_link_speed": br_max_speed,
                "node": ep.name,
                "unit_string": prop_str(ep, "AAPL,unit-string"),
                "device_type": prop_str(ep, "device_type"),
                "compatible": prop_str_list(ep, "compatible"),
            })

    apcie_darts = []
    for dname in ("dart-apcie0", "dart-apcie1", "dart-apcie2", "dart-apcie3"):
        dn = find_child(arm_io, dname)
        if dn is not None:
            apcie_darts.append(summarize_dart(dn))

    pcie0 = {
        "node": apcie_node.name,
        "compatible": prop_str_list(apcie_node, "compatible"),
        "ecam_base": apcie_regs[0]["base"],
        "ecam_size": apcie_regs[0]["size"],
        "rc_base": apcie_regs[1]["base"],
        "rc_size": apcie_regs[1]["size"],
        "phy_base": apcie_regs[2]["base"],
        "phy_size": apcie_regs[2]["size"],
        "phy_ip_base": apcie_regs[3]["base"],
        "phy_ip_size": apcie_regs[3]["size"],
        "axi_base": apcie_regs[4]["base"] if len(apcie_regs) > 4 else None,
        "axi_size": apcie_regs[4]["size"] if len(apcie_regs) > 4 else None,
        "refclk_base": apcie_regs[5]["base"] if len(apcie_regs) > 5 else None,
        "refclk_size": apcie_regs[5]["size"] if len(apcie_regs) > 5 else None,
        "bus_range": apcie_bus_range,
        "num_ports": num_ports,
        "msi_address": hex(prop_int(apcie_node, "msi-address") or 0),
        "msi_vector_offset": prop_int(apcie_node, "msi-vector-offset"),
        "irqs": prop_u32_list(apcie_node, "interrupts"),
        "ranges": apcie_ranges,
        "ports": apcie_ports,
        "darts": apcie_darts,
        "piodma": [
            summarize_device(n)
            for n in arm_io
            if re.match(r"^apcie\d+-piodma$", n.name)
        ],
        "endpoints": pcie0_endpoints,
        "_ecam_base": apcie_regs[0]["_base"],
        "_ecam_size": apcie_regs[0]["_size"],
        "_rc_base": apcie_regs[1]["_base"],
        "_msi_vector_offset": prop_int(apcie_node, "msi-vector-offset"),
    }

    # -----------------------------------------------------------------------
    # I2C controllers, Audio codecs/amps, and USB-C PD / ACE / CD3217 (hpmBusManager)
    # -----------------------------------------------------------------------
    i2c_controllers = []
    audio_i2c_devices = []
    usb_pd_controllers: list[dict[str, Any]] = []

    for n in arm_io:
        if not re.match(r"^i2c\d+$", n.name):
            continue
        dev = summarize_device(n)
        slaves = []
        for ch in n:
            s_compat = prop_str_list(ch, "compatible")
            s_addr = decode_i2c_slave_addr(ch)
            s_entry: dict[str, Any] = {
                "node": ch.name,
                "i2c_addr": hex(s_addr) if s_addr is not None else None,
                "compatible": s_compat,
                "irqs": prop_u32_list(ch, "interrupts"),
            }
            # Extract CD3217 / ACE USB-PD children under hpmBusManager
            if ch.name == "hpmBusManager" or any("usbc,manager" in c for c in s_compat):
                hpm_ports = []
                for hpm in ch:
                    h_addr = prop_int(hpm, "hpm-iic-addr")
                    h_port = {
                        "node": hpm.name,
                        "compatible": prop_str_list(hpm, "compatible"),
                        "i2c_addr": hex(h_addr) if h_addr is not None else None,
                        "port_number": prop_int(hpm, "port-number"),
                        "port_location": prop_str(hpm, "port-location"),
                        "port_type": prop_int(hpm, "port-type"),
                        "rid": prop_int(hpm, "rid"),
                        "fw_personality": prop_str(hpm, "usbc-fw-personality"),
                    }
                    hpm_ports.append(h_port)
                s_entry["ports"] = hpm_ports
                usb_pd_controllers.append({
                    "i2c_bus": n.name,
                    "i2c_bus_base": dev["regs"][0]["base"] if dev["regs"] else None,
                    "i2c_bus_irq": dev["irqs"][0] if dev["irqs"] else None,
                    "manager_node": ch.name,
                    "manager_i2c_addr": hex(s_addr) if s_addr is not None else None,
                    "compatible": s_compat,
                    "gpio_irqs": prop_u32_list(ch, "interrupts"),
                    "ports": hpm_ports,
                })

            slaves.append(s_entry)
            if any(
                "sn012776" in c or "cs42l84" in c or "tas5770" in c or "audio" in c
                for c in s_compat
            ):
                audio_i2c_devices.append({
                    "bus": n.name,
                    "bus_base": dev["regs"][0]["base"] if dev["regs"] else None,
                    "node": ch.name,
                    "i2c_addr": hex(s_addr) if s_addr is not None else None,
                    "compatible": s_compat,
                })
        dev["slaves"] = slaves
        i2c_controllers.append(dev)

    i2c_controllers.sort(key=lambda d: int(re.match(r"^i2c(\d+)$", d["node"]).group(1)))

    # -----------------------------------------------------------------------
    # USB4 / Thunderbolt: apciec0..N, usb-drd0..N, dart-usb0..N, atc-phy0..N, acio0..N
    # -----------------------------------------------------------------------
    apciec_list = []
    for idx in range(4):
        cn = find_child(arm_io, f"apciec{idx}")
        if cn is None:
            continue
        cregs = decode_regs(cn)
        dn = find_child(arm_io, f"dart-apciec{idx}")
        pn = find_child(arm_io, f"apciec{idx}-piodma")
        an = find_child(arm_io, f"acio{idx}")
        dan = find_child(arm_io, f"dart-acio{idx}")
        acpu = find_child(arm_io, f"acio-cpu{idx}")
        apciec_list.append({
            "index": idx,
            "node": cn.name,
            "compatible": prop_str_list(cn, "compatible"),
            "ecam_base": cregs[0]["base"],
            "ecam_size": cregs[0]["size"],
            "bus_range": prop_u32_list(cn, "bus-range"),
            "msi_address": hex(prop_int(cn, "msi-address") or 0),
            "msi_vector_offset": prop_int(cn, "msi-vector-offset"),
            "irqs": prop_u32_list(cn, "interrupts"),
            "ranges": decode_pcie_ranges(cn),
            "regs": cregs,
            "dart": summarize_dart(dn) if dn is not None else None,
            "piodma": summarize_device(pn) if pn is not None else None,
            "acio": summarize_device(an) if an is not None else None,
            "dart_acio": summarize_dart(dan) if dan is not None else None,
            "acio_cpu": summarize_device(acpu) if acpu is not None else None,
        })

    usb_ports = []
    for idx in range(4):
        un = find_child(arm_io, f"usb-drd{idx}")
        dn = find_child(arm_io, f"dart-usb{idx}")
        phyn = find_child(arm_io, f"atc-phy{idx}")
        if un is None and dn is None and phyn is None:
            continue
        entry: dict[str, Any] = {"index": idx}
        if un is not None:
            u = summarize_device(un)
            entry["usb_drd"] = {
                "node": u["node"],
                "compatible": u["compatible"],
                "dwc3_base": u["regs"][0]["base"],
                "dwc3_size": u["regs"][0]["size"],
                "irqs": u["irqs"],
                "regs": u["regs"],
            }
        if dn is not None:
            d = summarize_dart(dn)
            entry["dart_usb"] = {
                "node": d["node"],
                "compatible": d["compatible"],
                "base": d["regs"][0]["base"],
                "size": d["regs"][0]["size"],
                "blk_base": d["regs"][1]["base"] if len(d["regs"]) > 1 else None,
                "blk_size": d["regs"][1]["size"] if len(d["regs"]) > 1 else None,
                "irqs": d["irqs"],
                "sid_count": d["sid_count"],
                "vm_base": d.get("vm_base"),
                "vm_size": d.get("vm_size"),
                "mappers": d["mappers"],
                "regs": d["regs"],
            }
        if phyn is not None:
            p = summarize_device(phyn)
            entry["atc_phy"] = {
                "node": p["node"],
                "compatible": p["compatible"],
                "base": p["regs"][0]["base"],
                "size": p["regs"][0]["size"],
                "reg_count": len(p["regs"]),
            }
        usb_ports.append(entry)

    usb4_thunderbolt = {
        "apciec": apciec_list,
        "usb_ports": usb_ports,
        "usb_pd_controllers": usb_pd_controllers,
    }

    # -----------------------------------------------------------------------
    # Display Subsystem: disp0/dcp + dispext*/dcpext* + DARTs + dpxbar
    # -----------------------------------------------------------------------
    def extract_display_pipe(
        disp_name: str,
        dcp_names: tuple[str, ...],
        dart_disp_name: str,
        dart_dcp_names: tuple[str, ...],
        expert_names: tuple[str, ...],
    ) -> dict[str, Any] | None:
        dn = find_child(arm_io, disp_name)
        if dn is None:
            return None
        dcpn = find_child_any(arm_io, dcp_names)
        ddn = find_child(arm_io, dart_disp_name)
        dcn = find_child_any(arm_io, dart_dcp_names)
        exn = find_child_any(arm_io, expert_names)
        return {
            "disp": summarize_device(dn),
            "dcp": summarize_device(dcpn) if dcpn is not None else None,
            "dart_disp": summarize_dart(ddn) if ddn is not None else None,
            "dart_dcp": summarize_dart(dcn) if dcn is not None else None,
            "expert": summarize_device(exn) if exn is not None else None,
        }

    ext_pipes = []
    for i in range(4):
        dcp_candidates = ("dcpext", f"dcpext{i}") if i == 0 else (f"dcpext{i}",)
        dart_dcp_candidates = ("dart-dcpext", f"dart-dcpext{i}") if i == 0 else (f"dart-dcpext{i}",)
        expert_candidates = ("dcpext-expert", f"dcpext{i}-expert") if i == 0 else (f"dcpext{i}-expert",)
        pipe = extract_display_pipe(
            f"dispext{i}", dcp_candidates, f"dart-dispext{i}", dart_dcp_candidates, expert_candidates
        )
        if pipe is not None:
            ext_pipes.append(pipe)

    display = {
        "internal": extract_display_pipe("disp0", ("dcp",), "dart-disp0", ("dart-dcp",), ("dcp0-expert",)),
        "external": ext_pipes,
        "dpxbar": [
            summarize_device(n)
            for n in arm_io
            if re.match(r"^atc\d+-dpxbar$", n.name) or n.name == "display-crossbar0"
        ],
    }

    # -----------------------------------------------------------------------
    # GPU: Apple AGX (sgx + gfx-asc)
    # -----------------------------------------------------------------------
    sgx_node = req_arm_io("sgx")
    gfx_asc_node = find_child(arm_io, "gfx-asc")
    sgx_sum = summarize_device(sgx_node)
    gpu_region_base = prop_int(sgx_node, "gpu-region-base")
    gpu_region_size = prop_int(sgx_node, "gpu-region-size")
    gpu = {
        "sgx": {
            "node": sgx_sum["node"],
            "compatible": sgx_sum["compatible"],
            "base": sgx_sum["regs"][0]["base"],
            "size": sgx_sum["regs"][0]["size"],
            "regs": sgx_sum["regs"],
            "irqs": sgx_sum["irqs"],
            "architecture": meta["gpu_arch"],
            "core_mask_reg_offset": meta["gpu_core_mask_offset"],
            "max_cores": meta["gpu_max_cores"],
            "perf_state_count": prop_int(sgx_node, "perf-state-count"),
            "rtkit_private_vm_base": hex(prop_int(sgx_node, "rtkit-private-vm-region-base") or 0),
            "rtkit_private_vm_size": hex(prop_int(sgx_node, "rtkit-private-vm-region-size") or 0),
            "gfx_shared_region_base": hex(prop_int(sgx_node, "gfx-shared-region-base") or 0),
            "gfx_shared_region_size": hex(prop_int(sgx_node, "gfx-shared-region-size") or 0),
            "gpu_region_base": hex(gpu_region_base) if gpu_region_base is not None else None,
            "gpu_region_size": hex(gpu_region_size) if gpu_region_size is not None else None,
        },
        "gfx_asc": summarize_device(gfx_asc_node) if gfx_asc_node is not None else None,
    }

    # -----------------------------------------------------------------------
    # Input Subsystem: DockChannel MTP (keyboard + multi-touch/trackpad), SPI, SPMI
    # -----------------------------------------------------------------------
    dcmtp_node = find_child(arm_io, "dockchannel-mtp")
    mtp_node = find_child(arm_io, "mtp")
    dart_mtp_node = find_child(arm_io, "dart-mtp")

    mtp_children: list[dict[str, Any]] = []
    if dcmtp_node is not None:
        transport = find_child(dcmtp_node, "mtp-transport")
        if transport is not None:
            for sub in transport:
                mtp_children.append({
                    "node": sub.name,
                    "device_type": prop_str(sub, "device_type"),
                    "hid_merge_personality": prop_str(sub, "hid-merge-personality"),
                    "bootloader_type": prop_str(sub, "bootloader-type"),
                })

    spi_controllers = []
    for n in arm_io:
        if re.match(r"^spi\d+$", n.name):
            s = summarize_device(n)
            s["children"] = [
                {
                    "node": ch.name,
                    "compatible": prop_str_list(ch, "compatible"),
                    "irqs": prop_u32_list(ch, "interrupts"),
                }
                for ch in n
            ]
            spi_controllers.append(s)
    spi_controllers.sort(key=lambda d: int(re.sub(r"\D", "", d["node"]) or 0))

    spmi_controllers = []
    for n in arm_io:
        if re.match(r"^(?:nub|aop)-spmi\d+$", n.name):
            s = summarize_device(n)
            s["children"] = [
                {
                    "node": ch.name,
                    "compatible": prop_str_list(ch, "compatible"),
                    "irqs": prop_u32_list(ch, "interrupts"),
                }
                for ch in n
            ]
            spmi_controllers.append(s)

    dcmtp_summary = summarize_device(dcmtp_node) if dcmtp_node is not None else None
    if dcmtp_summary is not None:
        dcmtp_summary["fifo_size"] = hex(prop_int(dcmtp_node, "fifo-size") or 0)
        dcmtp_summary["mtp_hid_devices"] = mtp_children

    input_subsys = {
        "transport": "dockchannel-mtp" if dcmtp_node is not None else "spi-hid",
        "dockchannel_mtp": dcmtp_summary,
        "mtp": summarize_device(mtp_node) if mtp_node is not None else None,
        "dart_mtp": summarize_dart(dart_mtp_node) if dart_mtp_node is not None else None,
        "spi": spi_controllers,
        "spmi": spmi_controllers,
    }

    # -----------------------------------------------------------------------
    # Network: WLAN & Bluetooth (zero MAC addresses / zero PII)
    # -----------------------------------------------------------------------
    wlan_eps = [ep for ep in pcie0_endpoints if ep["node"].startswith("wlan")]
    bt_eps = [ep for ep in pcie0_endpoints if ep["node"].startswith("bluetooth")]
    wlan_node = find_child(arm_io, "wlan")
    bt_node = find_child(arm_io, "bluetooth")

    network = {
        "wlan": {
            "pcie_endpoint": wlan_eps[0] if wlan_eps else None,
            "module_instance": prop_str(wlan_node, "module-instance") if wlan_node is not None else None,
            "chip": "Broadcom BCM4387 (wlan-pcie,bcm4387)",
            "dart": "dart-apcie0 (mapper-apcie0-wlan)",
        },
        "bluetooth_pcie": {
            "pcie_endpoint": bt_eps[0] if bt_eps else None,
            "compatible": prop_str_list(bt_node, "compatible") if bt_node is not None else [],
            "chip": "Broadcom BCM4387 BT (wlan-pcie,bcm4387)",
            "dart": "dart-apcie0 (mapper-apcie0-bt)",
        },
    }

    # -----------------------------------------------------------------------
    # Audio: ADMAC, MCA switch & clusters, ALC, AOP audio, I2C codecs & amps
    # -----------------------------------------------------------------------
    mca_switch_node = find_child(arm_io, "mca-switch")
    mca_clusters = []
    for n in arm_io:
        if re.match(r"^mca\d+$", n.name):
            m = summarize_device(n)
            m["ports"] = [
                {"node": ch.name, "compatible": prop_str_list(ch, "compatible")}
                for ch in n
            ]
            mca_clusters.append(m)
    mca_clusters.sort(key=lambda d: int(re.sub(r"\D", "", d["node"]) or 0))

    alc0_node = find_child(arm_io, "alc0")
    aop_node = find_child(arm_io, "aop")

    audio = {
        "admac": [
            summarize_device(n) for n in arm_io if n.name.startswith("admac-")
        ],
        "mca_switch": summarize_device(mca_switch_node) if mca_switch_node is not None else None,
        "mca": mca_clusters,
        "alc": {
            "node": alc0_node.name,
            "compatible": prop_str_list(alc0_node, "compatible"),
            "children": [
                {"node": ch.name, "compatible": prop_str_list(ch, "compatible")}
                for ch in alc0_node
            ],
        } if alc0_node is not None else None,
        "aop": summarize_device(aop_node) if aop_node is not None else None,
        "i2c_codecs_and_amps": audio_i2c_devices,
    }

    # -----------------------------------------------------------------------
    # SMC
    # -----------------------------------------------------------------------
    smc_node = req_arm_io("smc")
    smc_sum = summarize_device(smc_node)
    smc = {
        "node": smc_sum["node"],
        "compatible": smc_sum["compatible"],
        "base": smc_sum["regs"][0]["base"],
        "size": smc_sum["regs"][0]["size"],
        "mailbox_base": hex(smc_sum["regs"][0]["_base"] + 0x8000),
        "irqs": smc_sum["irqs"],
        "regs": smc_sum["regs"],
        "_base": smc_sum["regs"][0]["_base"],
    }

    # -----------------------------------------------------------------------
    # Pinctrl / GPIO
    # -----------------------------------------------------------------------
    pinctrl = {
        "ap": summarize_device(find_child_any(arm_io, ("gpio", "gpio0"))),
        "aop": summarize_device(find_child_any(arm_io, ("aop-gpio", "aop-gpio0"))),
        "nub": summarize_device(find_child_any(arm_io, ("nub-gpio", "nub-gpio0"))),
        "smc": summarize_device(find_child_any(arm_io, ("smc-gpio", "smc-gpio0"))),
    }

    # -----------------------------------------------------------------------
    # Complete DART IOMMU Inventory
    # -----------------------------------------------------------------------
    all_darts = [summarize_dart(n) for n in arm_io if n.name.startswith("dart-")]

    # -----------------------------------------------------------------------
    # Recommended UEFI / Stage-2 MMIO mapping windows
    # -----------------------------------------------------------------------
    if chip_id == 0x8112:
        mmio_windows = [
            {"name": "MMIO_SOC_CORE_GPU_DISP_AIC_PMGR_ANS", "base": "0x200000000", "size": "0x80000000",
             "covers": "GPU sgx/gfx-asc (0x204m-0x206m), CPU impl (0x210m-0x211m), disp0/dcp (0x230m-0x231m), I2C/SPI/UART/DART-SIO (0x235m), ADMAC/MCA (0x238m), PMGR/AIC2/WDT/GPIO/SMC (0x23bm-0x23em), AOP/MTP (0x24am-0x24em), dispext0 (0x270m-0x271m), ANS2/SART (0x277m-0x27bm)"},
            {"name": "MMIO_ATC0_USB0_ACIO0_APCIEC0", "base": "0x380000000", "size": "0x40000000",
             "covers": "acio0/dart-acio0 (0x381m), usb-drd0/dart-usb0/atc-phy0 (0x382m-0x383m), apciec0 RC/DART (0x3a0m-0x3a2m), apciec0 ECAM (0x3b0m-0x3bfm)"},
            {"name": "APCIEC0_MMIO64_PREFETCH", "base": "0x400000000", "size": "0x80000000",
             "covers": "apciec0 (TB/USB4 port 0) 64-bit prefetchable window"},
            {"name": "APCIEC0_MMIO32_HOST", "base": "0x480000000", "size": "0x80000000",
             "covers": "apciec0 32-bit non-prefetchable & prefetchable windows"},
            {"name": "MMIO_ATC1_USB1_ACIO1_APCIEC1", "base": "0x500000000", "size": "0x40000000",
             "covers": "acio1/dart-acio1 (0x501m), usb-drd1/dart-usb1/atc-phy1 (0x502m-0x503m), apciec1 RC/DART (0x520m-0x522m), apciec1 ECAM (0x530m-0x53fm)"},
            {"name": "APCIEC1_MMIO64_PREFETCH", "base": "0x580000000", "size": "0x80000000",
             "covers": "apciec1 (TB/USB4 port 1) 64-bit prefetchable window"},
            {"name": "APCIEC1_MMIO32_HOST", "base": "0x600000000", "size": "0x80000000",
             "covers": "apciec1 32-bit non-prefetchable & prefetchable windows"},
            {"name": "PCIE0_RC_AND_ECAM", "base": "0x680000000", "size": "0x20000000",
             "covers": "apcie RC/PHY/ports/dart-apcie0 (0x680m-0x68cm) + apcie ECAM (0x690m-0x69fm, buses 0-8)"},
            {"name": "PCIE0_PREFETCH64", "base": "0x6a0000000", "size": "0x20000000",
             "covers": "apcie 64-bit prefetchable BAR window (512 MiB)"},
            {"name": "PCIE0_MMIO32_HOST", "base": "0x6c0000000", "size": "0x40000000",
             "covers": "apcie 32-bit non-prefetchable BAR window (bus 0xc0000000, translation 0x600000000)"},
            {"name": "VGIC_GICD", "base": "0xf00000000", "size": "0x10000",
             "covers": "m1n1 vGICv3 Distributor (36-bit guest PA window)"},
            {"name": "VGIC_GICR", "base": "0xf10000000", "size": hex(max_cpus * 0x20000),
             "covers": f"m1n1 vGICv3 Redistributors ({max_cpus} x 128 KiB)"},
        ]
    else:
        mmio_windows = [
            {"name": f"ARM_IO_RANGE_{i}", "base": r["parent_addr"], "size": r["size"], "covers": "arm-io bus range"}
            for i, r in enumerate(arm_io_ranges)
        ]

    # Full flat inventory of all arm-io direct children with MMIO regs or IRQs
    all_arm_io = []
    for n in arm_io:
        if "reg" in n._properties or "interrupts" in n._properties:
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
        "darts": all_darts,
        "recommended_mmio_windows": mmio_windows,
        "all_arm_io_devices": all_arm_io,
    }


# ---------------------------------------------------------------------------
# Validation: 1-to-1 ADT MMIO equivalence + Zero-PII verification
# ---------------------------------------------------------------------------

def collect_source_pii_tokens(adt: Any) -> list[tuple[str, str]]:
    """Collect real sensitive tokens from the live ADT strictly in-memory for leakage testing."""
    tokens: list[tuple[str, str]] = []

    def add_val(label: str, v: Any) -> None:
        if v is None:
            return
        if isinstance(v, bytes):
            s = v.split(b"\x00", 1)[0].decode("ascii", errors="ignore").strip()
            if len(s) >= 6:
                tokens.append((label, s))
            if len(v) == 6:  # MAC address bytes
                tokens.append((label + ":colon", ":".join(f"{b:02x}" for b in v)))
                tokens.append((label + ":hex", v.hex()))
            elif len(v) >= 8:
                tokens.append((label + ":hex", v.hex()))
        elif isinstance(v, str):
            s = v.strip()
            if len(s) >= 6:
                tokens.append((label, s))
        elif isinstance(v, int) and v > 0xFFFF:
            tokens.append((label + ":hex", f"{v:x}"))
            tokens.append((label + ":dec", str(v)))

    for k in ("serial-number", "mlb-serial-number", "config-number", "model-number"):
        add_val(f"root.{k}", adt.getprop(k))

    chosen = find_child(adt, "chosen")
    if chosen is not None:
        for k in (
            "unique-chip-id",
            "unique-device-id",
            "die-id",
            "mac-address-wifi0",
            "mac-address-bluetooth0",
            "boot-uuid",
            "apfs-preboot-uuid",
            "boot-nonce",
        ):
            add_val(f"chosen.{k}", chosen.getprop(k))

    return tokens


def verify_zero_pii(adt: Any, outputs: dict[str, str]) -> list[str]:
    """Verify zero PII tokens, UUIDs, MAC addresses, or forbidden keys exist in emitted outputs."""
    errors: list[str] = []
    pii_tokens = collect_source_pii_tokens(adt)

    for label, text in outputs.items():
        lower_text = text.lower()
        for tok_name, tok_val in pii_tokens:
            if tok_val.lower() in lower_text:
                errors.append(f"PII leak detected in {label}: matched {tok_name}")
        for m in UUID_RE.findall(text):
            errors.append(f"UUID pattern detected in {label}: {m}")
        for m in MAC_COLON_RE.findall(text):
            errors.append(f"MAC address pattern detected in {label}: {m}")

    return errors


def validate_manifest_against_adt(adt: Any, manifest: dict[str, Any]) -> list[str]:
    """Verify 1-to-1 match of all parsed MMIO regions against live ADT `get_reg()` + key invariants."""
    errors: list[str] = []

    def check(cond: bool, msg: str) -> None:
        if not cond:
            errors.append(msg)

    arm_io = adt["/arm-io"]

    # 1. Verify EVERY arm-io child reg[] matches adt['/arm-io'][name].get_reg(i) 1-to-1
    reg_checked = 0
    manifest_devs = {d["node"]: d for d in manifest["all_arm_io_devices"]}
    for node in arm_io:
        reg = node.getprop("reg")
        if not isinstance(reg, list):
            continue
        check(node.name in manifest_devs, f"Missing arm-io device in all_arm_io_devices: {node.name}")
        if node.name not in manifest_devs:
            continue
        m_regs = manifest_devs[node.name]["regs"]
        check(len(m_regs) == len(reg), f"{node.name}: reg count {len(m_regs)} != ADT {len(reg)}")
        for idx in range(min(len(m_regs), len(reg))):
            adt_base, adt_size = node.get_reg(idx)
            m_base = int(m_regs[idx]["base"], 16)
            m_size = int(m_regs[idx]["size"], 16)
            check(
                m_base == adt_base and m_size == adt_size,
                f"MMIO mismatch on {node.name}[{idx}]: manifest {m_base:#x}+{m_size:#x} vs ADT {adt_base:#x}+{adt_size:#x}",
            )
            reg_checked += 1

    # 2. Verify all DART entries in manifest['darts'] match ADT 1-to-1
    dart_checked = 0
    adt_darts = {n.name: n for n in arm_io if n.name.startswith("dart-")}
    check(len(manifest["darts"]) == len(adt_darts), f"DART count {len(manifest['darts'])} != ADT {len(adt_darts)}")
    for d in manifest["darts"]:
        dn = adt_darts.get(d["node"])
        check(dn is not None, f"Unexpected DART {d['node']}")
        if dn is not None:
            for idx, r in enumerate(d["regs"]):
                ab, asz = dn.get_reg(idx)
                check(int(r["base"], 16) == ab and int(r["size"], 16) == asz, f"DART {d['node']}[{idx}] mismatch")
                dart_checked += 1

    # 3. Verify VRAM & PRAM against ADT root nodes
    for key, adt_name in (("vram_framebuffer", "vram"), ("pram", "pram")):
        node = find_child(adt, adt_name)
        val = manifest["platform"].get(key)
        if node is not None and val is not None:
            ab, asz = node.get_reg(0)
            check(int(val["base"], 16) == ab and int(val["size"], 16) == asz, f"{key} mismatch vs ADT /{adt_name}")

    # 4. Verify subsystem cross-consistency (T8112 / Mac14,2 specific sanity assertions)
    chip_id = int(manifest["platform"]["chip_id"], 16)
    check(manifest["platform"]["ref_clock_hz"] == 24_000_000, "ref_clock_hz != 24 MHz")

    if chip_id == 0x8112:
        topo = manifest["cpu_topology"]
        check(topo["max_cpus"] == 8, f"Expected 8 CPUs, got {topo['max_cpus']}")
        check(topo["cluster_count"] == 2, f"Expected 2 clusters, got {topo['cluster_count']}")
        check(topo["e_core_count"] == 4 and topo["p_core_count"] == 4, "Expected 4E + 4P")
        expected_mpidrs = [0x0, 0x1, 0x2, 0x3, 0x10100, 0x10101, 0x10102, 0x10103]
        actual_mpidrs = [int(c["mpidr"], 16) for c in topo["cpus"]]
        check(actual_mpidrs == expected_mpidrs, f"MPIDR mismatch: {actual_mpidrs} != {expected_mpidrs}")

        core = manifest["core"]
        check(int(core["aic"]["base"], 16) == 0x23B0C0000, "AIC2 base != 0x23b0c0000")
        check(int(core["aic"]["event_base"], 16) == 0x23B0C8000, "AIC2 event_base != 0x23b0c8000")
        check(int(core["pmgr"]["pmgr_base"], 16) == 0x23B000000, "PMGR base != 0x23b000000")
        check(int(core["pmgr"]["pmgr1_base"], 16) == 0x23B700000, "PMGR1 base != 0x23b700000")
        check(int(core["pmgr"]["cpu_start_base"], 16) == 0x23B734000, "PMGR cpu_start_base != 0x23b734000")
        check(int(core["uart0"]["base"], 16) == 0x235200000 and core["uart0"]["irq"] == 739, "UART0 mismatch")
        check(int(core["watchdog"]["base"], 16) == 0x23D2B0000 and core["watchdog"]["irq"] == 379, "WDT mismatch")

        ans = manifest["storage"]["ans"]
        sart = manifest["storage"]["sart"]
        check(int(ans["asc_base"], 16) == 0x277400000, "ANS ASC base mismatch")
        check(int(ans["nvme_base"], 16) == 0x27BCC0000 and ans["nvme_irq"] == 724, "ANS2 NVMe mismatch")
        check(int(sart["base"], 16) == 0x27BC50000 and sart["sart_version"] == 3, "SARTv3 mismatch")

        pcie0 = manifest["pcie0"]
        check(int(pcie0["ecam_base"], 16) == 0x690000000 and pcie0["msi_vector_offset"] == 793, "PCIe0 mismatch")
        check(len(manifest["usb4_thunderbolt"]["usb_ports"]) == 2, "Expected 2 USB-DRD ports")
        check(len(manifest["usb4_thunderbolt"]["apciec"]) == 2, "Expected 2 apciec controllers")
        check(len(manifest["usb4_thunderbolt"]["usb_pd_controllers"]) == 1, "Expected 1 hpmBusManager (CD3217)")
        check(int(manifest["gpu"]["sgx"]["base"], 16) == 0x204000000, "SGX base mismatch")
        check(int(manifest["gpu"]["gfx_asc"]["regs"][0]["base"], 16) == 0x206400000, "gfx-asc base mismatch")
        check(int(manifest["smc"]["base"], 16) == 0x23E400000, "SMC base mismatch")
        check(len(manifest["darts"]) == 24, f"Expected 24 DARTs, got {len(manifest['darts'])}")

    if not errors:
        print(
            f"[OK] ADT 1-to-1 MMIO validation passed: {reg_checked} arm-io MMIO regions + "
            f"{dart_checked} DART regions ({len(manifest['darts'])} DARTs) verified."
        )
    return errors


# ---------------------------------------------------------------------------
# Freestanding C11 Header Generator
# ---------------------------------------------------------------------------

def generate_c_header(manifest: dict[str, Any]) -> str:
    p = manifest["platform"]
    soc = p["soc"]
    soc_l = soc.lower()
    model_macro = re.sub(r"[^A-Za-z0-9]+", "_", p["model"]).upper()
    guard = f"{soc}_{model_macro}_H_"

    topo = manifest["cpu_topology"]
    core = manifest["core"]
    ans = manifest["storage"]["ans"]
    sart = manifest["storage"]["sart"]
    pcie0 = manifest["pcie0"]
    usb_ports = manifest["usb4_thunderbolt"]["usb_ports"]
    apciec = manifest["usb4_thunderbolt"]["apciec"]
    usb_pd = manifest["usb4_thunderbolt"]["usb_pd_controllers"]
    disp0 = manifest["display"]["internal"]
    dispexts = manifest["display"]["external"]
    gpu = manifest["gpu"]
    inp = manifest["input"]
    smc = manifest["smc"]
    pin = manifest["pinctrl"]
    audio = manifest["audio"]

    vgic_key = next(k for k in p if k.startswith("vgic_hypervisor_"))
    vgic = p[vgic_key]

    def u64_hex(hex_str: str) -> str:
        return f"0x{int(hex_str, 16):X}ULL"

    def u32_val(v: int) -> str:
        return f"{v}U"

    def u32_hex(v: int) -> str:
        return f"0x{v:X}U"

    # Identify PCIe MMIO32 and Prefetch64 ranges dynamically
    mmio32_r = next((r for r in pcie0["ranges"] if r["space"] == "mmio32"), None)
    pref64_r = next((r for r in pcie0["ranges"] if r["space"] == "mmio64"), None)

    aic_ver = core["aic"]["version"]
    aic_pfx = f"{soc}_AIC{aic_ver}"

    # Format MPIDR list cleanly by cluster
    mpidr_rows = []
    for cl in topo["clusters"]:
        row = ", ".join(f"0x{int(m, 16):05X}ULL" for m in cl["mpidrs"])
        mpidr_rows.append(f"        {row}")
    mpidr_block = ", \\\n".join(mpidr_rows)

    lines: list[str] = [
        "/* SPDX-License-Identifier: BSD-2-Clause-Patent */",
        "/*",
        f" * Apple {soc} ({p['marketing_name']}) / {p['model']} ({p['target_type']}) Hardware Manifest Header",
        " *",
        f" * Auto-generated by hardware/parse_adt.py from live {p['model']} binary ADT dump",
        " * via m1n1/adt.py with 1-to-1 MMIO validation and zero PII.",
        " * Freestanding C11 header (requires only <stdint.h>).",
        " */",
        "",
        f"#ifndef {guard}",
        f"#define {guard}",
        "",
        "#include <stdint.h>",
        "",
        "/* ==========================================================================",
        " * Platform & Memory",
        " * ========================================================================== */",
        f"#define {soc}_CHIP_ID                     {u32_val(int(p['chip_id'], 16))}  /* {p['chip_id']} */",
        f"#define {soc}_BOARD_ID                    {u32_hex(int(p['board_id'], 16))}",
        f"#define {soc}_PA_BITS                     {u32_val(p['pa_bits'])}",
        f"#define {soc}_REF_CLOCK_HZ                {u32_val(p['ref_clock_hz'])}",
        f"#define {soc}_DRAM_BASE                   {u64_hex(p['dram']['base'])}",
        f"#define {soc}_{model_macro}_DRAM_SIZE           {u64_hex(p['dram']['size'])}",
    ]
    if p.get("vram_framebuffer"):
        lines.extend([
            f"#define {soc}_{model_macro}_VRAM_FB_BASE        {u64_hex(p['vram_framebuffer']['base'])}",
            f"#define {soc}_{model_macro}_VRAM_FB_SIZE        {u64_hex(p['vram_framebuffer']['size'])}",
        ])
    if p.get("pram"):
        lines.extend([
            f"#define {soc}_{model_macro}_PRAM_BASE           {u64_hex(p['pram']['base'])}",
            f"#define {soc}_{model_macro}_PRAM_SIZE           {u64_hex(p['pram']['size'])}",
        ])

    lines.extend([
        "",
        "/* ==========================================================================",
        f" * CPU Topology ({topo['layout_summary']})",
        " * ========================================================================== */",
        f"#define {soc}_CPU_COUNT                   {u32_val(topo['max_cpus'])}",
        f"#define {soc}_CLUSTER_COUNT               {u32_val(topo['cluster_count'])}",
        f"#define {soc}_E_CORE_COUNT                {u32_val(topo['e_core_count'])}",
        f"#define {soc}_P_CORE_COUNT                {u32_val(topo['p_core_count'])}",
    ])
    for cl in topo["clusters"]:
        cid = cl["cluster_id"]
        lines.append(f"#define {soc}_CLUSTER{cid}_CORE_COUNT         {u32_val(cl['core_count'])}")
    for cl in topo["clusters"]:
        cid = cl["cluster_id"]
        lines.append(f"#define {soc}_CLUSTER{cid}_L2_SIZE            {u64_hex(hex(cl['l2_cache_bytes']))}")

    e_midr = next((cl["midr_part"] for cl in topo["clusters"] if cl["type"] == "E"), "0x0")
    p_midr = next((cl["midr_part"] for cl in topo["clusters"] if cl["type"] == "P"), "0x0")
    lines.extend([
        f"#define {soc}_MIDR_PART_ECORE             {u32_hex(int(e_midr, 16))}",
        f"#define {soc}_MIDR_PART_PCORE             {u32_hex(int(p_midr, 16))}",
        "",
        f"#define {soc}_CPU_MPIDR_LIST \\",
        "    { \\",
        f"{mpidr_block}  \\",
        "    }",
        "",
        "/* ==========================================================================",
        f" * Hypervisor vGICv3 Window ({p['pa_bits']}-bit Guest PA)",
        " * ========================================================================== */",
        f"#define {soc}_VGIC_GICD_BASE              {u64_hex(vgic['gicd_base'])}",
        f"#define {soc}_VGIC_GICD_SIZE              {u64_hex(vgic['gicd_size'])}",
        f"#define {soc}_VGIC_GICR_BASE              {u64_hex(vgic['gicr_base'])}",
        f"#define {soc}_VGIC_GICR_STRIDE            {u64_hex(vgic['gicr_stride'])}",
        f"#define {soc}_VGIC_GICR_SIZE              ({soc}_CPU_COUNT * {soc}_VGIC_GICR_STRIDE)",
        f"#define {soc}_VGIC_GITS_BASE              {u64_hex(vgic['gits_base'])}",
        "",
        "/* ==========================================================================",
        f" * Core SoC Peripherals (AIC{aic_ver}, PMGR, Watchdog, UART)",
        " * ========================================================================== */",
        f"#define {aic_pfx}_BASE                   {u64_hex(core['aic']['base'])}",
        f"#define {aic_pfx}_SIZE                   {u64_hex(core['aic']['size'])}",
        f"#define {aic_pfx}_EVENT_OFFSET           {u64_hex(core['aic']['event_offset'])}",
        f"#define {aic_pfx}_EVENT_BASE             {u64_hex(core['aic']['event_base'])}",
        f"#define {aic_pfx}_IRQ_CFG_OFFSET         {u64_hex(core['aic']['irq_cfg_offset'])}",
        f"#define {aic_pfx}_CAP0_OFFSET            {u64_hex(core['aic']['cap0_offset'])}",
        f"#define {aic_pfx}_MAXNUMIRQ_OFFSET       {u64_hex(core['aic']['maxnumirq_offset'])}",
    ])
    if core["aic"].get("timebase"):
        lines.extend([
            f"#define {aic_pfx}_TIMEBASE_BASE          {u64_hex(core['aic']['timebase']['base'])}",
            f"#define {aic_pfx}_TIMEBASE_SIZE          {u64_hex(core['aic']['timebase']['size'])}",
        ])

    lines.extend([
        "",
        f"#define {soc}_PMGR_BASE                   {u64_hex(core['pmgr']['pmgr_base'])}",
        f"#define {soc}_PMGR_SIZE                   {u64_hex(core['pmgr']['pmgr_size'])}",
        f"#define {soc}_PMGR1_BASE                  {u64_hex(core['pmgr']['pmgr1_base'])}",
        f"#define {soc}_PMGR1_SIZE                  {u64_hex(core['pmgr']['pmgr1_size'])}",
    ])
    if core["pmgr"].get("mini_pmgr_base"):
        lines.extend([
            f"#define {soc}_MINI_PMGR_BASE              {u64_hex(core['pmgr']['mini_pmgr_base'])}",
            f"#define {soc}_MINI_PMGR_SIZE              {u64_hex(core['pmgr']['mini_pmgr_size'])}",
        ])
    lines.extend([
        f"#define {soc}_PMGR_CPU_START_OFFSET       {u64_hex(core['pmgr']['cpu_start_offset'])}",
        f"#define {soc}_PMGR_CPU_START_BASE         {u64_hex(core['pmgr']['cpu_start_base'])}",
        f"#define {soc}_PMGR_IRQ                    {u32_val(core['pmgr']['irqs'][0])}",
        "",
        f"#define {soc}_WDT_BASE                    {u64_hex(core['watchdog']['base'])}",
        f"#define {soc}_WDT_SIZE                    {u64_hex(core['watchdog']['size'])}",
        f"#define {soc}_WDT_IRQ                     {u32_val(core['watchdog']['irq'])}",
        "",
        f"#define {soc}_UART0_BASE                  {u64_hex(core['uart0']['base'])}",
        f"#define {soc}_UART0_SIZE                  {u64_hex(core['uart0']['size'])}",
        f"#define {soc}_UART0_IRQ                   {u32_val(core['uart0']['irq'])}",
    ])
    if core.get("dockchannel_uart"):
        dcu = core["dockchannel_uart"]
        lines.extend([
            f"#define {soc}_DOCKCHANNEL_UART_BASE       {u64_hex(dcu['regs'][0]['base'])}",
            f"#define {soc}_DOCKCHANNEL_UART_SIZE       {u64_hex(dcu['regs'][0]['size'])}",
            f"#define {soc}_DOCKCHANNEL_UART_IRQ        {u32_val(dcu['irqs'][0])}",
        ])

    lines.extend([
        "",
        "/* ==========================================================================",
        f" * Internal Storage (ANS2 NVMe + ASC Mailbox + SARTv{sart['sart_version']})",
        " * ========================================================================== */",
        f"#define {soc}_ANS_ASC_BASE                {u64_hex(ans['asc_base'])}",
        f"#define {soc}_ANS_ASC_SIZE                {u64_hex(ans['asc_size'])}",
        f"#define {soc}_ANS_MAILBOX_BASE            {u64_hex(ans['mailbox_base'])}",
        f"#define {soc}_ANS_NVMMU_BASE              {u64_hex(ans['nvmmu_base'])}",
        f"#define {soc}_ANS_NVMMU_SIZE              {u64_hex(ans['nvmmu_size'])}",
        f"#define {soc}_ANS_NVME_BASE               {u64_hex(ans['nvme_base'])}",
        f"#define {soc}_ANS_NVME_SIZE               {u64_hex(ans['nvme_size'])}",
        f"#define {soc}_ANS_MAILBOX_IRQ_BASE        {u32_val(min(ans['mailbox_irqs']))}",
        f"#define {soc}_ANS_NVME_IRQ                {u32_val(ans['nvme_irq'])}",
        f"#define {soc}_SART_ANS_BASE               {u64_hex(sart['base'])}",
        f"#define {soc}_SART_ANS_SIZE               {u64_hex(sart['size'])}",
        f"#define {soc}_SART_ANS_VERSION            {u32_val(sart['sart_version'])}",
        "",
        "/* ==========================================================================",
        " * PCIe Root Complex (apcie: WLAN + Bluetooth BCM4387)",
        " * ========================================================================== */",
        f"#define {soc}_PCIE0_ECAM_BASE             {u64_hex(pcie0['ecam_base'])}",
        f"#define {soc}_PCIE0_ECAM_SIZE             {u64_hex(pcie0['ecam_size'])}",
        f"#define {soc}_PCIE0_BUS_MIN               {u32_val(pcie0['bus_range'][0])}",
        f"#define {soc}_PCIE0_BUS_MAX               {u32_val(pcie0['bus_range'][1])}",
        f"#define {soc}_PCIE0_NUM_PORTS             {u32_val(pcie0['num_ports'])}",
        f"#define {soc}_PCIE0_RC_BASE               {u64_hex(pcie0['rc_base'])}",
        f"#define {soc}_PCIE0_RC_SIZE               {u64_hex(pcie0['rc_size'])}",
        f"#define {soc}_PCIE0_PHY_BASE              {u64_hex(pcie0['phy_base'])}",
        f"#define {soc}_PCIE0_PHY_IP_BASE           {u64_hex(pcie0['phy_ip_base'])}",
        f"#define {soc}_PCIE0_MSI_DOORBELL          {u64_hex(pcie0['msi_address'])}",
        f"#define {soc}_PCIE0_MSI_AIC_BASE          {u32_val(pcie0['msi_vector_offset'])}",
    ])
    if mmio32_r:
        lines.extend([
            f"#define {soc}_PCIE0_MMIO32_BUS_BASE       {u64_hex(mmio32_r['bus_addr'])}",
            f"#define {soc}_PCIE0_MMIO32_HOST_BASE      {u64_hex(mmio32_r['host_addr'])}",
            f"#define {soc}_PCIE0_MMIO32_SIZE           {u64_hex(mmio32_r['size'])}",
            f"#define {soc}_PCIE0_MMIO32_TRANSLATION    {u64_hex(mmio32_r['translation_host_minus_bus'])}",
        ])
    if pref64_r:
        lines.extend([
            f"#define {soc}_PCIE0_PREFETCH_BASE         {u64_hex(pref64_r['host_addr'])}",
            f"#define {soc}_PCIE0_PREFETCH_SIZE         {u64_hex(pref64_r['size'])}",
        ])
    for port in pcie0["ports"]:
        pi = port["port"]
        lines.extend([
            f"#define {soc}_PCIE0_PORT{pi}_CONFIG_BASE     {u64_hex(port['config_base'])}",
            f"#define {soc}_PCIE0_PORT{pi}_LTSSM_BASE      {u64_hex(port['ltssm_base'])}",
        ])
    for d in pcie0["darts"]:
        d_tag = d["node"].upper().replace("-", "_")
        lines.extend([
            f"#define {soc}_{d_tag}_BASE            {u64_hex(d['regs'][0]['base'])}",
            f"#define {soc}_{d_tag}_SIZE            {u64_hex(d['regs'][0]['size'])}",
            f"#define {soc}_{d_tag}_IRQ             {u32_val(d['irqs'][0])}",
        ])

    lines.extend([
        "",
        "/* ==========================================================================",
        " * USB4 / Thunderbolt (apciec0..1, usb-drd0..1, dart-usb0..1, atc-phy0..1, CD3217)",
        " * ========================================================================== */",
        f"#define {soc}_{model_macro}_NUM_APCIEC          {u32_val(len(apciec))}",
        f"#define {soc}_{model_macro}_NUM_USB_DRD         {u32_val(len(usb_ports))}",
    ])
    for c in apciec:
        i = c["index"]
        lines.extend([
            f"#define {soc}_APCIEC{i}_ECAM_BASE            {u64_hex(c['ecam_base'])}",
            f"#define {soc}_APCIEC{i}_ECAM_SIZE            {u64_hex(c['ecam_size'])}",
            f"#define {soc}_APCIEC{i}_IRQ                  {u32_val(c['irqs'][0])}",
            f"#define {soc}_APCIEC{i}_MSI_AIC_BASE         {u32_val(c['msi_vector_offset'])}",
        ])
        if len(c["ranges"]) >= 2:
            lines.extend([
                f"#define {soc}_APCIEC{i}_PREFETCH64_BASE      {u64_hex(c['ranges'][0]['host_addr'])}",
                f"#define {soc}_APCIEC{i}_PREFETCH64_SIZE      {u64_hex(c['ranges'][0]['size'])}",
                f"#define {soc}_APCIEC{i}_MMIO32_HOST_BASE     {u64_hex(c['ranges'][1]['host_addr'])}",
                f"#define {soc}_APCIEC{i}_MMIO32_SIZE          {u64_hex(c['ranges'][1]['size'])}",
            ])
        if c.get("dart"):
            lines.extend([
                f"#define {soc}_DART_APCIEC{i}_BASE            {u64_hex(c['dart']['regs'][0]['base'])}",
                f"#define {soc}_DART_APCIEC{i}_SIZE            {u64_hex(c['dart']['regs'][0]['size'])}",
                f"#define {soc}_DART_APCIEC{i}_IRQ             {u32_val(c['dart']['irqs'][0])}",
            ])
        if c.get("acio"):
            lines.append(f"#define {soc}_ACIO{i}_BASE                   {u64_hex(c['acio']['regs'][0]['base'])}")
        if c.get("dart_acio"):
            lines.extend([
                f"#define {soc}_DART_ACIO{i}_BASE              {u64_hex(c['dart_acio']['regs'][0]['base'])}",
                f"#define {soc}_DART_ACIO{i}_IRQ               {u32_val(c['dart_acio']['irqs'][0])}",
            ])

    lines.append("")
    for u in usb_ports:
        i = u["index"]
        if "usb_drd" in u:
            lines.extend([
                f"#define {soc}_USB_DRD{i}_BASE                {u64_hex(u['usb_drd']['dwc3_base'])}",
                f"#define {soc}_USB_DRD{i}_SIZE                {u64_hex(u['usb_drd']['dwc3_size'])}",
                f"#define {soc}_USB_DRD{i}_IRQ_BASE            {u32_val(u['usb_drd']['irqs'][0])}",
            ])
        if "dart_usb" in u:
            lines.extend([
                f"#define {soc}_DART_USB{i}_BASE               {u64_hex(u['dart_usb']['base'])}",
                f"#define {soc}_DART_USB{i}_SIZE               {u64_hex(u['dart_usb']['size'])}",
                f"#define {soc}_DART_USB{i}_BLK_BASE           {u64_hex(u['dart_usb']['blk_base'])}",
                f"#define {soc}_DART_USB{i}_IRQ                {u32_val(u['dart_usb']['irqs'][0])}",
            ])
        if "atc_phy" in u:
            lines.append(f"#define {soc}_ATC_PHY{i}_BASE                {u64_hex(u['atc_phy']['base'])}")

    if usb_pd:
        mgr = usb_pd[0]
        m_bus = re.match(r"^i2c(\d+)$", mgr["i2c_bus"])
        bus_idx = int(m_bus.group(1)) if m_bus else 0
        lines.extend([
            "",
            f"/* USB-C PD / ACE / CD3217 controllers on {mgr['i2c_bus']} */",
            f"#define {soc}_USBC_PD_I2C_BUS              {u32_val(bus_idx)}",
            f"#define {soc}_USBC_PD_MANAGER_ADDR         {u32_hex(int(mgr['manager_i2c_addr'], 16))}",
        ])
        for hp in mgr["ports"]:
            if hp.get("i2c_addr"):
                tag = hp["node"].upper()
                lines.append(
                    f"#define {soc}_USBC_CD3217_{tag}_ADDR        {u32_hex(int(hp['i2c_addr'], 16))}"
                )

    lines.extend([
        "",
        "/* ==========================================================================",
        " * Display Subsystem (disp0/dcp + dispext0/dcpext + DARTs)",
        " * ========================================================================== */",
        f"#define {soc}_DISP0_BASE                  {u64_hex(disp0['disp']['regs'][0]['base'])}",
        f"#define {soc}_DISP0_SIZE                  {u64_hex(disp0['disp']['regs'][0]['size'])}",
        f"#define {soc}_DISP0_IRQ_BASE              {u32_val(min(disp0['disp']['irqs']))}",
        f"#define {soc}_DCP0_BASE                   {u64_hex(disp0['dcp']['regs'][0]['base'])}",
        f"#define {soc}_DCP0_SIZE                   {u64_hex(disp0['dcp']['regs'][0]['size'])}",
        f"#define {soc}_DCP0_IRQ_BASE               {u32_val(min(disp0['dcp']['irqs']))}",
        f"#define {soc}_DART_DISP0_BASE             {u64_hex(disp0['dart_disp']['regs'][0]['base'])}",
        f"#define {soc}_DART_DISP0_SIZE             {u64_hex(disp0['dart_disp']['regs'][0]['size'])}",
        f"#define {soc}_DART_DISP0_IRQ              {u32_val(disp0['dart_disp']['irqs'][0])}",
        f"#define {soc}_DART_DCP0_BASE              {u64_hex(disp0['dart_dcp']['regs'][0]['base'])}",
        f"#define {soc}_DART_DCP0_SIZE              {u64_hex(disp0['dart_dcp']['regs'][0]['size'])}",
    ])
    for i, ext in enumerate(dispexts):
        lines.extend([
            f"#define {soc}_DISPEXT{i}_BASE               {u64_hex(ext['disp']['regs'][0]['base'])}",
            f"#define {soc}_DISPEXT{i}_SIZE               {u64_hex(ext['disp']['regs'][0]['size'])}",
            f"#define {soc}_DCPEXT{i}_BASE                {u64_hex(ext['dcp']['regs'][0]['base'])}",
            f"#define {soc}_DCPEXT{i}_SIZE                {u64_hex(ext['dcp']['regs'][0]['size'])}",
            f"#define {soc}_DART_DISPEXT{i}_BASE          {u64_hex(ext['dart_disp']['regs'][0]['base'])}",
            f"#define {soc}_DART_DCPEXT{i}_BASE           {u64_hex(ext['dart_dcp']['regs'][0]['base'])}",
            f"#define {soc}_DART_DISPEXT{i}_IRQ           {u32_val(ext['dart_disp']['irqs'][0])}",
        ])

    lines.extend([
        "",
        "/* ==========================================================================",
        f" * GPU ({gpu['sgx']['architecture']}: sgx + gfx-asc)",
        " * ========================================================================== */",
        f"#define {soc}_GPU_SGX_BASE                {u64_hex(gpu['sgx']['base'])}",
        f"#define {soc}_GPU_SGX_SIZE                {u64_hex(gpu['sgx']['size'])}",
        f"#define {soc}_GPU_SGX_AUX_BASE            {u64_hex(gpu['sgx']['regs'][1]['base'])}",
        f"#define {soc}_GPU_SGX_AUX_SIZE            {u64_hex(gpu['sgx']['regs'][1]['size'])}",
        f"#define {soc}_GPU_SGX_IRQ_BASE            {u32_val(gpu['sgx']['irqs'][0])}",
        f"#define {soc}_GPU_GFX_ASC_BASE            {u64_hex(gpu['gfx_asc']['regs'][0]['base'])}",
        f"#define {soc}_GPU_GFX_ASC_SIZE            {u64_hex(gpu['gfx_asc']['regs'][0]['size'])}",
        f"#define {soc}_GPU_GFX_ASC_IRQ_BASE        {u32_val(min(gpu['gfx_asc']['irqs']))}",
        "",
        "/* ==========================================================================",
        " * Input Subsystem (DockChannel MTP Keyboard/Trackpad + SPI + SPMI)",
        " * ========================================================================== */",
    ])
    if inp.get("dockchannel_mtp"):
        lines.extend([
            f"#define {soc}_DOCKCHANNEL_MTP_BASE        {u64_hex(inp['dockchannel_mtp']['regs'][0]['base'])}",
            f"#define {soc}_DOCKCHANNEL_MTP_SIZE        {u64_hex(inp['dockchannel_mtp']['regs'][0]['size'])}",
            f"#define {soc}_DOCKCHANNEL_MTP_IRQ         {u32_val(inp['dockchannel_mtp']['irqs'][0])}",
        ])
    if inp.get("mtp"):
        lines.extend([
            f"#define {soc}_MTP_ASC_BASE                {u64_hex(inp['mtp']['regs'][0]['base'])}",
            f"#define {soc}_MTP_ASC_SIZE                {u64_hex(inp['mtp']['regs'][0]['size'])}",
            f"#define {soc}_MTP_IRQ_BASE                {u32_val(min(inp['mtp']['irqs']))}",
        ])
    if inp.get("dart_mtp"):
        lines.extend([
            f"#define {soc}_DART_MTP_BASE               {u64_hex(inp['dart_mtp']['regs'][0]['base'])}",
            f"#define {soc}_DART_MTP_SIZE               {u64_hex(inp['dart_mtp']['regs'][0]['size'])}",
            f"#define {soc}_DART_MTP_IRQ                {u32_val(inp['dart_mtp']['irqs'][0])}",
        ])
    for sp in inp["spi"]:
        tag = sp["node"].upper()
        lines.extend([
            f"#define {soc}_{tag}_BASE                   {u64_hex(sp['regs'][0]['base'])}",
            f"#define {soc}_{tag}_SIZE                   {u64_hex(sp['regs'][0]['size'])}",
            f"#define {soc}_{tag}_IRQ                    {u32_val(sp['irqs'][0])}",
        ])
    for spm in inp["spmi"]:
        tag = spm["node"].upper().replace("-", "_")
        lines.extend([
            f"#define {soc}_{tag}_BASE              {u64_hex(spm['regs'][0]['base'])}",
            f"#define {soc}_{tag}_SIZE              {u64_hex(spm['regs'][0]['size'])}",
        ])

    lines.extend([
        "",
        "/* ==========================================================================",
        " * Audio (ADMAC, MCA, Codecs/Amps), SMC, Pinctrl, I2C",
        " * ========================================================================== */",
    ])
    for adm in audio["admac"]:
        tag = adm["node"].upper().replace("-", "_")
        lines.extend([
            f"#define {f'{soc}_{tag}_BASE':34s} {u64_hex(adm['regs'][0]['base'])}",
            f"#define {f'{soc}_{tag}_SIZE':34s} {u64_hex(adm['regs'][0]['size'])}",
            f"#define {f'{soc}_{tag}_IRQ':34s} {u32_val(adm['irqs'][0])}",
        ])
    if audio.get("mca_switch"):
        ms = audio["mca_switch"]
        lines.extend([
            f"#define {soc}_MCA_SWITCH_BASE             {u64_hex(ms['regs'][0]['base'])}",
            f"#define {soc}_MCA_SWITCH_SIZE             {u64_hex(ms['regs'][0]['size'])}",
            f"#define {soc}_MCA_SWITCH_DMA_BASE         {u64_hex(ms['regs'][1]['base'])}",
        ])
    for m in audio["mca"]:
        tag = m["node"].upper()
        lines.extend([
            f"#define {soc}_{tag}_BASE                   {u64_hex(m['regs'][0]['base'])}",
            f"#define {soc}_{tag}_IRQ                    {u32_val(m['irqs'][0])}",
        ])

    sn_count = sum(1 for a in audio["i2c_codecs_and_amps"] if any("sn012776" in c for c in a["compatible"]))
    cs_dev = next((a for a in audio["i2c_codecs_and_amps"] if any("cs42l84" in c for c in a["compatible"])), None)
    if cs_dev:
        m_cs = re.match(r"^i2c(\d+)$", cs_dev["bus"])
        cs_bus = int(m_cs.group(1)) if m_cs else 0
        lines.extend([
            f"#define {soc}_AUDIO_CODEC_CS42L84_I2C_BUS {u32_val(cs_bus)}",
            f"#define {soc}_AUDIO_CODEC_CS42L84_ADDR    {u32_hex(int(cs_dev['i2c_addr'], 16))}",
        ])
    if sn_count:
        lines.append(f"#define {soc}_AUDIO_AMP_SN012776_COUNT    {u32_val(sn_count)}")

    lines.extend([
        "",
        f"#define {soc}_SMC_BASE                    {u64_hex(smc['base'])}",
        f"#define {soc}_SMC_SIZE                    {u64_hex(smc['size'])}",
        f"#define {soc}_SMC_MAILBOX_BASE            {u64_hex(smc['mailbox_base'])}",
        f"#define {soc}_SMC_IRQ_BASE                {u32_val(min(smc['irqs']))}",
        "",
        f"#define {soc}_PINCTRL_AP_BASE             {u64_hex(pin['ap']['regs'][0]['base'])}",
        f"#define {soc}_PINCTRL_AP_SIZE             {u64_hex(pin['ap']['regs'][0]['size'])}",
        f"#define {soc}_PINCTRL_AOP_BASE            {u64_hex(pin['aop']['regs'][0]['base'])}",
        f"#define {soc}_PINCTRL_NUB_BASE            {u64_hex(pin['nub']['regs'][0]['base'])}",
        f"#define {soc}_PINCTRL_SMC_BASE            {u64_hex(pin['smc']['regs'][0]['base'])}",
        "",
    ])
    for i2c in manifest["i2c"]:
        m_i2c = re.match(r"^i2c(\d+)$", i2c["node"])
        if m_i2c:
            idx = int(m_i2c.group(1))
            lines.append(f"#define {soc}_I2C{idx}_BASE                   {u64_hex(i2c['regs'][0]['base'])}")
            lines.append(f"#define {soc}_I2C{idx}_IRQ                    {u32_val(i2c['irqs'][0])}")

    lines.extend([
        "",
        "/* ==========================================================================",
        f" * DART IOMMU Instances ({len(manifest['darts'])} total, dart,t8110)",
        " * ========================================================================== */",
        f"#define {soc}_DART_COUNT                  {u32_val(len(manifest['darts']))}",
    ])
    for d in manifest["darts"]:
        tag = d["node"].upper().replace("-", "_")
        if tag in ("DART_APCIE0", "DART_APCIEC0", "DART_APCIEC1", "DART_ACIO0", "DART_ACIO1",
                   "DART_USB0", "DART_USB1", "DART_DISP0", "DART_DISPEXT0", "DART_MTP"):
            continue
        if tag == "DART_DCP":
            continue
        if tag == "DART_DCPEXT":
            continue
        lines.append(f"#define {f'{soc}_{tag}_BASE':34s} {u64_hex(d['regs'][0]['base'])}")
        if d["irqs"]:
            lines.append(f"#define {f'{soc}_{tag}_IRQ':34s} {u32_val(d['irqs'][0])}")

    lines.extend([
        "",
        "/* ==========================================================================",
        " * Static Topology Descriptor Structs & Compile-Time Invariants (C11)",
        " * ========================================================================== */",
        "typedef struct {",
        "    uint64_t base;",
        "    uint64_t size;",
        f"}} {soc_l}_mmio_region_t;",
        "",
        "typedef struct {",
        "    uint32_t cluster_id;",
        "    uint32_t core_count;",
        "    uint32_t efficiency_class;",
        "    uint64_t l2_cache_bytes;",
        f"}} {soc_l}_cluster_desc_t;",
        "",
        f"_Static_assert({soc}_E_CORE_COUNT + {soc}_P_CORE_COUNT == {soc}_CPU_COUNT,",
        f'               "{soc} E+P core count mismatch");',
    ])

    cluster_sum = " + ".join(f"{soc}_CLUSTER{cl['cluster_id']}_CORE_COUNT" for cl in topo["clusters"])
    lines.extend([
        f"_Static_assert({cluster_sum} == {soc}_CPU_COUNT,",
        f'               "{soc} cluster core sum mismatch");',
        f"_Static_assert({aic_pfx}_BASE + {aic_pfx}_EVENT_OFFSET == {aic_pfx}_EVENT_BASE,",
        f'               "{soc} AIC{aic_ver} event block offset mismatch");',
        f"_Static_assert({soc}_PMGR1_BASE + {soc}_PMGR_CPU_START_OFFSET == {soc}_PMGR_CPU_START_BASE,",
        f'               "{soc} PMGR CPU start offset mismatch");',
    ])
    if mmio32_r:
        lines.extend([
            f"_Static_assert({soc}_PCIE0_MMIO32_BUS_BASE + {soc}_PCIE0_MMIO32_TRANSLATION ==",
            f"               {soc}_PCIE0_MMIO32_HOST_BASE,",
            f'               "{soc} PCIe0 32-bit window translation mismatch");',
        ])

    lines.extend([
        "",
        f"#endif /* {guard} */",
        "",
    ])
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# CLI Entrypoint
# ---------------------------------------------------------------------------

def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--input",
        default="/Volumes/w11-dev/cache/mac14_2_adt_live.bin",
        help="Path to live binary Apple Device Tree (ADT) dump",
    )
    parser.add_argument(
        "--json",
        default="/Users/nikitasyzdykov/Desktop/w11/hardware/t8112_mac14_2.json",
        help="Output path for structured JSON hardware manifest",
    )
    parser.add_argument(
        "--header",
        default="/Users/nikitasyzdykov/Desktop/w11/hardware/t8112_mac14_2.h",
        help="Output path for freestanding C11 header",
    )
    parser.add_argument(
        "--m1n1-path",
        default=None,
        help=f"Path to m1n1 proxyclient directory (default: {DEFAULT_M1N1_PROXYCLIENT})",
    )
    parser.add_argument(
        "--validate",
        action="store_true",
        help="Run 1-to-1 ADT MMIO equivalence and zero-PII verification checks",
    )
    args = parser.parse_args()

    load_adt = import_load_adt(args.m1n1_path)
    raw = Path(args.input).read_bytes()
    adt = load_adt(raw)

    manifest = extract_manifest(adt, args.input)
    clean = strip_internal(manifest)
    json_text = json.dumps(clean, indent=2) + "\n"
    header_text = generate_c_header(clean) if args.header else ""

    if args.validate:
        errors = validate_manifest_against_adt(adt, clean)
        pii_errors = verify_zero_pii(
            adt,
            {"json": json_text, **({"header": header_text} if header_text else {})},
        )
        errors.extend(pii_errors)
        if not pii_errors:
            print("[OK] Zero-PII verification passed (0 leaked serials/ECIDs/UDIDs/UUIDs/MACs).")
        if errors:
            for e in errors:
                print(f"[FAIL] {e}", file=sys.stderr)
            return 1

    out_json = Path(args.json)
    out_json.parent.mkdir(parents=True, exist_ok=True)
    out_json.write_text(json_text, encoding="utf-8")
    print(f"[OK] Wrote {out_json}")

    if args.header:
        out_hdr = Path(args.header)
        out_hdr.parent.mkdir(parents=True, exist_ok=True)
        out_hdr.write_text(header_text, encoding="utf-8")
        print(f"[OK] Wrote {out_hdr}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
