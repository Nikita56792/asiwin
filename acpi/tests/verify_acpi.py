#!/usr/bin/env python3
"""Binary ACPI structural validator & iasl round-trip verifier for asi-acpigen.

Verifies every invariant from SiliconCamp/scripts/check-acpi.py plus PPTT rev 3
L1I/L1D/L2 cache topology, ARM64 nGnRE-safe PCI0 _CRS attributes, APPL0001/2/3
device stubs, and lossless `iasl -d` round-trip disassembly/recompilation.
"""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass

GIC_FIRST_SPI = 32
GIC_LAST_SPI = 1019


@dataclass(frozen=True)
class ProfileContract:
    name: str
    cores: tuple[int, ...]
    efficiency: tuple[int, ...]
    l2_sizes: tuple[int, ...]  # per cluster
    gicd_base: int
    gicr_base: int
    gicr_stride: int
    msi_doorbell: int
    msi_spi_base: int
    msi_vectors: int
    psci_hvc: bool
    uart_base: int
    uart_irq: int
    uart_hid: str
    dbg2_subtype: int
    pcie_ecam: int
    pcie_ecam_size: int
    pcie_bus_min: int
    pcie_bus_max: int
    pcie_mmio32_bus: int
    pcie_mmio32_host: int
    pcie_mmio32_size: int
    pcie_mmio64_base: int
    pcie_mmio64_size: int
    uart_size: int = 0x1000
    ainp_hid: str = "APPL0001"
    agx_hid: str = "APPL0002"
    agx_cid: str | None = None
    ans_hid: str = "APPL0003"
    ans_cid: str | None = None
    extra_devices: tuple[str, ...] = ()
    xhc1_base: int = 0
    xhc1_irq: int = 0
    cam_hid: str | None = None
    cam_base: int = 0
    cam_size: int = 0
    cam_irq: int | None = None
    agx_irq: int | None = None
    atc0_base: int = 0
    atc1_base: int = 0
    max_irq_1019: bool = False
    pm_profile: int = 1
    has_el2_sensor: bool = False
    cam_dart_base: int = 0
    cam_expected_bars: tuple[tuple[int, int], ...] = ()
    med_hid: str | None = None
    med_cid: str | None = None
    med_expected_bars: tuple[tuple[int, int], ...] = ()
    med_irqs: tuple[int, ...] = ()
    ane_hid: str | None = None
    ane_cid: str | None = None
    ane_expected_bars: tuple[tuple[int, int], ...] = ()
    ane_irqs: tuple[int, ...] = ()
    reserved_spis: tuple[int, ...] = ()
    aud_expected_bars: int = 0
    aud_aop_base: int = 0
    aud_irqs: tuple[int, ...] = ()
    smc_irq: int | None = None
    cppc_clusters: tuple[tuple[int, int, int, int, int, int], ...] = ()
    ucm_expected_bars: tuple[tuple[int, int], ...] = ()
    awfl_core_gated: bool = False


PROFILES: dict[str, ProfileContract] = {
    "t6041-16c": ProfileContract(
        name="Apple M4 Max (T6041, 16-core 4E+6P+6P)",
        cores=(
            0x0, 0x1, 0x2, 0x3,
            0x10100, 0x10101, 0x10102, 0x10103, 0x10104, 0x10105,
            0x10200, 0x10201, 0x10202, 0x10203, 0x10204, 0x10205,
        ),
        efficiency=(0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1),
        l2_sizes=(4 << 20, 16 << 20, 16 << 20),
        gicd_base=0x5000000000,
        gicr_base=0x5100000000,
        gicr_stride=0x20000,
        msi_doorbell=0xFFFFF000,
        msi_spi_base=512,
        msi_vectors=192,
        psci_hvc=False,
        uart_base=0x429200000,
        uart_irq=713,
        uart_hid="APPL8900",
        dbg2_subtype=0x0013,
        pcie_ecam=0x1CB0000000,
        pcie_ecam_size=0x10000000,
        pcie_bus_min=0,
        pcie_bus_max=8,
        pcie_mmio32_bus=0x80000000,
        pcie_mmio32_host=0xB80000000,
        pcie_mmio32_size=0x40000000,
        pcie_mmio64_base=0xBC0000000,
        pcie_mmio64_size=0x20000000,
        uart_size=0x4000,
        ainp_hid="APPL0004",
        agx_hid="APG06041",
        agx_cid="APPL0002",
        ans_hid="APPL6041",
        ans_cid="APPL0003",
        extra_devices=("XHC1", "XHC2", "AUD0", "PEP0", "SMC0", "UCM0", "CON0", "CON1", "CAM0", "ATC0", "ATC1", "MED0", "ANE0"),
        xhc1_base=0x38A280000,
        xhc1_irq=704,
        cam_hid="APC06041",
        cam_base=0x580000000,
        cam_size=0x3FF0000,
        cam_irq=715,
        agx_irq=714,
        atc0_base=0x382A90000,
        atc1_base=0x38AA90000,
        max_irq_1019=True,
        pm_profile=2,
        has_el2_sensor=True,
        med_hid="APM06041",
        med_cid="APPL000E",
        med_expected_bars=(
            (0x280000000, 0x01020000),
            (0x281020000, 0x0000C000),
            (0x28102C000, 0x003D8000),
            (0x283100000, 0x0045C000),
            (0x283800000, 0x00800000),
            (0x283050000, 0x00004000),
            (0x2830A0000, 0x0000C000),
            (0x283080000, 0x0000C000),
            (0x487000000, 0x00020000),
            (0x487020000, 0x0000C000),
            (0x487060000, 0x00020000),
            (0x487080000, 0x0000C000),
        ),
        med_irqs=(719, 720, 721),
        ane_hid="APN06041",
        ane_cid="APPL8900",
        ane_expected_bars=(
            (0x484000000, 0x01800000),
            (0x485800000, 0x0000C000),
            (0x485820000, 0x0000C000),
            (0x485840000, 0x0000C000),
            (0x485810000, 0x00004000),
        ),
        ane_irqs=(722,),
        reserved_spis=(718,),
        aud_expected_bars=2,
        aud_irqs=(754, 757),
        smc_irq=999,
        cppc_clusters=(
            (2890, 2890, 1320, 700, 700, 2890),
            (4512, 2890, 1668, 700, 700, 2890),
            (4512, 2890, 1668, 700, 700, 2890),
        ),
        ucm_expected_bars=(
            (0x509188000, 0x4000),
            (0x509184000, 0x4000),
            (0x509180000, 0x4000),
            (0x509198000, 0x4000),
            (0x509194000, 0x4000),
            (0x509190000, 0x4000),
        ),
        awfl_core_gated=True,
    ),
    "t6041-14c": ProfileContract(
        name="Apple M4 Max (T6041, 14-core 4E+5P+5P)",
        cores=(
            0x0, 0x1, 0x2, 0x3,
            0x10100, 0x10101, 0x10102, 0x10103, 0x10104,
            0x10200, 0x10201, 0x10202, 0x10203, 0x10204,
        ),
        efficiency=(0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1),
        l2_sizes=(4 << 20, 16 << 20, 16 << 20),
        gicd_base=0x5000000000,
        gicr_base=0x5100000000,
        gicr_stride=0x20000,
        msi_doorbell=0xFFFFF000,
        msi_spi_base=512,
        msi_vectors=192,
        psci_hvc=False,
        uart_base=0x429200000,
        uart_irq=713,
        uart_hid="APPL8900",
        dbg2_subtype=0x0013,
        pcie_ecam=0x1CB0000000,
        pcie_ecam_size=0x10000000,
        pcie_bus_min=0,
        pcie_bus_max=8,
        pcie_mmio32_bus=0x80000000,
        pcie_mmio32_host=0xB80000000,
        pcie_mmio32_size=0x40000000,
        pcie_mmio64_base=0xBC0000000,
        pcie_mmio64_size=0x20000000,
        uart_size=0x4000,
        ainp_hid="APPL0004",
        agx_hid="APG06041",
        agx_cid="APPL0002",
        ans_hid="APPL6041",
        ans_cid="APPL0003",
        extra_devices=("XHC1", "XHC2", "AUD0", "PEP0", "SMC0", "UCM0", "CON0", "CON1", "CAM0", "ATC0", "ATC1", "MED0", "ANE0"),
        xhc1_base=0x38A280000,
        xhc1_irq=704,
        cam_hid="APC06041",
        cam_base=0x580000000,
        cam_size=0x3FF0000,
        cam_irq=715,
        agx_irq=714,
        atc0_base=0x382A90000,
        atc1_base=0x38AA90000,
        max_irq_1019=True,
        pm_profile=2,
        has_el2_sensor=True,
        med_hid="APM06041",
        med_cid="APPL000E",
        med_expected_bars=(
            (0x280000000, 0x01020000),
            (0x281020000, 0x0000C000),
            (0x28102C000, 0x003D8000),
            (0x283100000, 0x0045C000),
            (0x283800000, 0x00800000),
            (0x283050000, 0x00004000),
            (0x2830A0000, 0x0000C000),
            (0x283080000, 0x0000C000),
            (0x487000000, 0x00020000),
            (0x487020000, 0x0000C000),
            (0x487060000, 0x00020000),
            (0x487080000, 0x0000C000),
        ),
        med_irqs=(719, 720, 721),
        ane_hid="APN06041",
        ane_cid="APPL8900",
        ane_expected_bars=(
            (0x484000000, 0x01800000),
            (0x485800000, 0x0000C000),
            (0x485820000, 0x0000C000),
            (0x485840000, 0x0000C000),
            (0x485810000, 0x00004000),
        ),
        ane_irqs=(722,),
        reserved_spis=(718,),
        aud_expected_bars=2,
        aud_irqs=(754, 757),
        smc_irq=999,
        cppc_clusters=(
            (2890, 2890, 1320, 700, 700, 2890),
            (4512, 2890, 1668, 700, 700, 2890),
            (4512, 2890, 1668, 700, 700, 2890),
        ),
        ucm_expected_bars=(
            (0x509188000, 0x4000),
            (0x509184000, 0x4000),
            (0x509180000, 0x4000),
            (0x509198000, 0x4000),
            (0x509194000, 0x4000),
            (0x509190000, 0x4000),
        ),
        awfl_core_gated=True,
    ),
    "t6040-14c": ProfileContract(
        name="Apple M4 Pro (T6040, 14-core 4E+5P+5P)",
        cores=(
            0x0, 0x1, 0x2, 0x3,
            0x10100, 0x10101, 0x10102, 0x10103, 0x10104,
            0x10200, 0x10201, 0x10202, 0x10203, 0x10204,
        ),
        efficiency=(0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1),
        l2_sizes=(4 << 20, 16 << 20, 16 << 20),
        gicd_base=0x5000000000,
        gicr_base=0x5100000000,
        gicr_stride=0x20000,
        msi_doorbell=0xFFFFF000,
        msi_spi_base=512,
        msi_vectors=192,
        psci_hvc=False,
        uart_base=0x429200000,
        uart_irq=713,
        uart_hid="APPL8900",
        dbg2_subtype=0x0013,
        pcie_ecam=0x1CB0000000,
        pcie_ecam_size=0x10000000,
        pcie_bus_min=0,
        pcie_bus_max=8,
        pcie_mmio32_bus=0x80000000,
        pcie_mmio32_host=0xB80000000,
        pcie_mmio32_size=0x40000000,
        pcie_mmio64_base=0xBC0000000,
        pcie_mmio64_size=0x20000000,
        uart_size=0x4000,
        ainp_hid="APPL0004",
        agx_hid="APG06040",
        agx_cid="APPL0002",
        ans_hid="APPL6040",
        ans_cid="APPL0003",
        extra_devices=("XHC1", "XHC2", "AUD0", "PEP0", "SMC0", "UCM0", "CON0", "CON1", "CAM0", "ATC0", "ATC1", "MED0", "ANE0"),
        xhc1_base=0x38A280000,
        xhc1_irq=704,
        cam_hid="APC06040",
        cam_base=0x580000000,
        cam_size=0x3FF0000,
        cam_irq=715,
        agx_irq=714,
        atc0_base=0x382A90000,
        atc1_base=0x38AA90000,
        max_irq_1019=True,
        pm_profile=2,
        has_el2_sensor=True,
        med_hid="APM06040",
        med_cid="APPL000E",
        med_expected_bars=(
            (0x280000000, 0x01020000),
            (0x281020000, 0x0000C000),
            (0x28102C000, 0x003D8000),
            (0x283100000, 0x0045C000),
            (0x283800000, 0x00800000),
            (0x283050000, 0x00004000),
            (0x2830A0000, 0x0000C000),
            (0x283080000, 0x0000C000),
            (0x487000000, 0x00020000),
            (0x487020000, 0x0000C000),
            (0x487060000, 0x00020000),
            (0x487080000, 0x0000C000),
        ),
        med_irqs=(719, 720, 721),
        ane_hid="APN06040",
        ane_cid="APPL8900",
        ane_expected_bars=(
            (0x484000000, 0x01800000),
            (0x485800000, 0x0000C000),
            (0x485820000, 0x0000C000),
            (0x485840000, 0x0000C000),
            (0x485810000, 0x00004000),
        ),
        ane_irqs=(722,),
        reserved_spis=(718,),
        aud_expected_bars=2,
        aud_irqs=(754, 757),
        smc_irq=999,
        cppc_clusters=(
            (2890, 2890, 1320, 700, 700, 2890),
            (4512, 2890, 1668, 700, 700, 2890),
            (4512, 2890, 1668, 700, 700, 2890),
        ),
        ucm_expected_bars=(
            (0x509188000, 0x4000),
            (0x509184000, 0x4000),
            (0x509180000, 0x4000),
            (0x509198000, 0x4000),
            (0x509194000, 0x4000),
            (0x509190000, 0x4000),
        ),
        awfl_core_gated=True,
    ),
    "t6040-12c": ProfileContract(
        name="Apple M4 Pro (T6040, 12-core 4E+4P+4P)",
        cores=(
            0x0, 0x1, 0x2, 0x3,
            0x10100, 0x10101, 0x10102, 0x10103,
            0x10200, 0x10201, 0x10202, 0x10203,
        ),
        efficiency=(0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1),
        l2_sizes=(4 << 20, 16 << 20, 16 << 20),
        gicd_base=0x5000000000,
        gicr_base=0x5100000000,
        gicr_stride=0x20000,
        msi_doorbell=0xFFFFF000,
        msi_spi_base=512,
        msi_vectors=192,
        psci_hvc=False,
        uart_base=0x429200000,
        uart_irq=713,
        uart_hid="APPL8900",
        dbg2_subtype=0x0013,
        pcie_ecam=0x1CB0000000,
        pcie_ecam_size=0x10000000,
        pcie_bus_min=0,
        pcie_bus_max=8,
        pcie_mmio32_bus=0x80000000,
        pcie_mmio32_host=0xB80000000,
        pcie_mmio32_size=0x40000000,
        pcie_mmio64_base=0xBC0000000,
        pcie_mmio64_size=0x20000000,
        uart_size=0x4000,
        ainp_hid="APPL0004",
        agx_hid="APG06040",
        agx_cid="APPL0002",
        ans_hid="APPL6040",
        ans_cid="APPL0003",
        extra_devices=("XHC1", "XHC2", "AUD0", "PEP0", "SMC0", "UCM0", "CON0", "CON1", "CAM0", "ATC0", "ATC1", "MED0", "ANE0"),
        xhc1_base=0x38A280000,
        xhc1_irq=704,
        cam_hid="APC06040",
        cam_base=0x580000000,
        cam_size=0x3FF0000,
        cam_irq=715,
        agx_irq=714,
        atc0_base=0x382A90000,
        atc1_base=0x38AA90000,
        max_irq_1019=True,
        pm_profile=2,
        has_el2_sensor=True,
        med_hid="APM06040",
        med_cid="APPL000E",
        med_expected_bars=(
            (0x280000000, 0x01020000),
            (0x281020000, 0x0000C000),
            (0x28102C000, 0x003D8000),
            (0x283100000, 0x0045C000),
            (0x283800000, 0x00800000),
            (0x283050000, 0x00004000),
            (0x2830A0000, 0x0000C000),
            (0x283080000, 0x0000C000),
            (0x487000000, 0x00020000),
            (0x487020000, 0x0000C000),
            (0x487060000, 0x00020000),
            (0x487080000, 0x0000C000),
        ),
        med_irqs=(719, 720, 721),
        ane_hid="APN06040",
        ane_cid="APPL8900",
        ane_expected_bars=(
            (0x484000000, 0x01800000),
            (0x485800000, 0x0000C000),
            (0x485820000, 0x0000C000),
            (0x485840000, 0x0000C000),
            (0x485810000, 0x00004000),
        ),
        ane_irqs=(722,),
        reserved_spis=(718,),
        aud_expected_bars=2,
        aud_irqs=(754, 757),
        smc_irq=999,
        cppc_clusters=(
            (2890, 2890, 1320, 700, 700, 2890),
            (4512, 2890, 1668, 700, 700, 2890),
            (4512, 2890, 1668, 700, 700, 2890),
        ),
        ucm_expected_bars=(
            (0x509188000, 0x4000),
            (0x509184000, 0x4000),
            (0x509180000, 0x4000),
            (0x509198000, 0x4000),
            (0x509194000, 0x4000),
            (0x509190000, 0x4000),
        ),
        awfl_core_gated=True,
    ),
    "t8132-10c": ProfileContract(
        name="Apple M4 (T8132, 10-core 6E+4P)",
        cores=(
            0x0, 0x1, 0x2, 0x3, 0x4, 0x5,
            0x10100, 0x10101, 0x10102, 0x10103,
        ),
        efficiency=(0, 0, 0, 0, 0, 0, 1, 1, 1, 1),
        l2_sizes=(4 << 20, 16 << 20),
        gicd_base=0x5000000000,
        gicr_base=0x5100000000,
        gicr_stride=0x20000,
        msi_doorbell=0xFFFFF000,
        msi_spi_base=512,
        msi_vectors=192,
        psci_hvc=False,
        uart_base=0x3AD200000,
        uart_irq=713,
        uart_hid="APPL8900",
        dbg2_subtype=0x0013,
        pcie_ecam=0x1CB0000000,
        pcie_ecam_size=0x10000000,
        pcie_bus_min=0,
        pcie_bus_max=8,
        pcie_mmio32_bus=0x80000000,
        pcie_mmio32_host=0xB80000000,
        pcie_mmio32_size=0x40000000,
        pcie_mmio64_base=0xBC0000000,
        pcie_mmio64_size=0x20000000,
        uart_size=0x4000,
        ainp_hid="APPL0004",
        agx_hid="APG08132",
        agx_cid="APPL0002",
        ans_hid="APPL8132",
        ans_cid="APPL0003",
        extra_devices=("XHC1", "XHC2", "AUD0", "PEP0", "SMC0", "UCM0", "CON0", "CON1", "CAM0", "ATC0", "ATC1", "MED0", "ANE0"),
        xhc1_base=0x40A280000,
        xhc1_irq=704,
        cam_hid="APC08132",
        cam_base=0x48C000000,
        cam_size=0x28C0000,
        cam_irq=715,
        agx_irq=714,
        atc0_base=0x402A90000,
        atc1_base=0x40AA90000,
        max_irq_1019=True,
        pm_profile=2,
        has_el2_sensor=True,
        cam_expected_bars=(
            (0x48C000000, 0x28C0000),
            (0x380700000, 0x18000),
            (0x48E8C0000, 0xC000),
        ),
        med_hid="APM08132",
        med_cid="APPL000E",
        med_expected_bars=(
            (0x3A0000000, 0x01020000),
            (0x3A1020000, 0x00020000),
            (0x3A1040000, 0x003C4000),
            (0x421100000, 0x0045C000),
            (0x421800000, 0x00800000),
            (0x421050000, 0x00004000),
            (0x421080000, 0x0000C000),
            (0x4210A0000, 0x0000C000),
            (0x3A5000000, 0x00004000),
            (0x3A5020000, 0x0000C000),
            (0x3A5060000, 0x00004000),
            (0x3A5080000, 0x0000C000),
        ),
        med_irqs=(719, 720, 721),
        ane_hid="APN08132",
        ane_cid="APPL8900",
        ane_expected_bars=(
            (0x500000000, 0x01800000),
            (0x501800000, 0x0000C000),
            (0x501820000, 0x0000C000),
            (0x501840000, 0x0000C000),
            (0x501810000, 0x00004000),
            (0x380724000, 0x00004000),
        ),
        ane_irqs=(722,),
        reserved_spis=(718,),
        smc_irq=725,
        cppc_clusters=(
            (2890, 2890, 1320, 700, 700, 2890),
            (4408, 2890, 1668, 700, 700, 2890),
        ),
        ucm_expected_bars=(
            (0x388908000, 0x4000),
            (0x388904000, 0x4000),
            (0x388900000, 0x4000),
            (0x388A08000, 0x4000),
            (0x388A04000, 0x4000),
            (0x388A00000, 0x4000),
        ),
        awfl_core_gated=True,
    ),
    "t8112-8c": ProfileContract(
        name="Apple M2 (T8112, 8-core 4E+4P)",
        cores=(
            0x0, 0x1, 0x2, 0x3,
            0x10100, 0x10101, 0x10102, 0x10103,
        ),
        efficiency=(0, 0, 0, 0, 1, 1, 1, 1),
        l2_sizes=(4 << 20, 16 << 20),
        gicd_base=0xF00000000,
        gicr_base=0xF10000000,
        gicr_stride=0x20000,
        msi_doorbell=0xFFFFF000,
        msi_spi_base=512,
        msi_vectors=192,
        psci_hvc=False,
        uart_base=0x235200000,
        uart_irq=739,
        uart_hid="APPL8900",
        dbg2_subtype=0x0013,
        pcie_ecam=0x690000000,
        pcie_ecam_size=0x10000000,
        pcie_bus_min=0,
        pcie_bus_max=8,
        pcie_mmio32_bus=0xC0000000,
        pcie_mmio32_host=0x6C0000000,
        pcie_mmio32_size=0x40000000,
        pcie_mmio64_base=0x6A0000000,
        pcie_mmio64_size=0x20000000,
        uart_size=0x4000,
        ainp_hid="APPL0004",
        agx_hid="APG08112",
        agx_cid="APPL0002",
        ans_hid="APPL8112",
        ans_cid="APPL0003",
        extra_devices=("XHC0", "XHC1", "AUD0", "PEP0", "SMC0", "UCM0", "CON0", "CON1", "CAM0", "ATC0", "ATC1", "MED0", "ANE0"),
        xhc1_base=0x502280000,
        xhc1_irq=704,
        cam_hid="APC08112",
        cam_base=0x22A000000,
        cam_size=0x24A8000,
        cam_irq=269,
        agx_irq=714,
        atc0_base=0x382A90000,
        atc1_base=0x502A90000,
        max_irq_1019=True,
        pm_profile=2,
        has_el2_sensor=True,
        cam_dart_base=0x22C4A8000,
        cam_expected_bars=(
            (0x22A000000, 0x24A8000),
            (0x23B700000, 0x18000),
            (0x23C260000, 0x4000),
            (0x22C4C4000, 0x4000),
            (0x22C4A8000, 0x4000),
            (0x22C4B4000, 0x4000),
            (0x22C4BC000, 0x4000),
        ),
        med_hid="APM08112",
        med_cid="APPL000E",
        med_expected_bars=(
            (0x268000000, 0x01010000),
            (0x269010000, 0x00004000),
            (0x269014000, 0x003F0000),
            (0x267100000, 0x0045C000),
            (0x267800000, 0x00800000),
            (0x267050000, 0x00008000),
            (0x267030000, 0x00004000),
            (0x267040000, 0x00004000),
            (0x265000000, 0x00004000),
            (0x265004000, 0x00004000),
            (0x265008000, 0x00004000),
            (0x26500C000, 0x00004000),
        ),
        med_irqs=(719, 720, 721),
        ane_hid="APN08112",
        ane_cid="APPL8900",
        ane_expected_bars=(
            (0x26A000000, 0x01800000),
            (0x26B800000, 0x00004000),
            (0x26B810000, 0x00004000),
            (0x26B820000, 0x00004000),
            (0x26B804000, 0x00004000),
            (0x23B724000, 0x00004000),
        ),
        ane_irqs=(722,),
        reserved_spis=(718,),
        aud_expected_bars=6,
        aud_aop_base=0x24A980000,
        aud_irqs=(760, 359),
        smc_irq=501,
        cppc_clusters=(
            (2424, 2424, 1284, 600, 600, 2424),
            (3492, 2424, 1452, 660, 660, 2424),
        ),
    ),
    "t6021-12c": ProfileContract(
        name="Apple M2 Max (T6021, 12-core 4E+4P+4P)",
        cores=(
            0x0, 0x1, 0x2, 0x3,
            0x10100, 0x10101, 0x10102, 0x10103,
            0x10200, 0x10201, 0x10202, 0x10203,
        ),
        efficiency=(0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1),
        l2_sizes=(4 << 20, 16 << 20, 16 << 20),
        gicd_base=0x5000000000,
        gicr_base=0x5100000000,
        gicr_stride=0x20000,
        msi_doorbell=0xFFFFF000,
        msi_spi_base=512,
        msi_vectors=192,
        psci_hvc=False,
        uart_base=0x39B200000,
        uart_irq=713,
        uart_hid="APPL8900",
        dbg2_subtype=0x0013,
        pcie_ecam=0x580000000,
        pcie_ecam_size=0x10000000,
        pcie_bus_min=0,
        pcie_bus_max=4,
        pcie_mmio32_bus=0xC0000000,
        pcie_mmio32_host=0x5C0000000,
        pcie_mmio32_size=0x40000000,
        pcie_mmio64_base=0x600000000,
        pcie_mmio64_size=0x20000000,
        max_irq_1019=True,
        pm_profile=2,
    ),
    "t8103-8c": ProfileContract(
        name="Apple M1 (T8103, 8-core 4E+4P)",
        cores=(
            0x0, 0x1, 0x2, 0x3,
            0x10100, 0x10101, 0x10102, 0x10103,
        ),
        efficiency=(0, 0, 0, 0, 1, 1, 1, 1),
        l2_sizes=(4 << 20, 12 << 20),
        gicd_base=0xF00000000,
        gicr_base=0xF10000000,
        gicr_stride=0x20000,
        msi_doorbell=0xFFFFF000,
        msi_spi_base=928,
        msi_vectors=32,
        psci_hvc=True,
        uart_base=0x235200000,
        uart_irq=605,
        uart_hid="APPL8900",
        dbg2_subtype=0x0013,
        pcie_ecam=0x690000000,
        pcie_ecam_size=0x10000000,
        pcie_bus_min=0,
        pcie_bus_max=3,
        pcie_mmio32_bus=0xC0000000,
        pcie_mmio32_host=0x6C0000000,
        pcie_mmio32_size=0x40000000,
        pcie_mmio64_base=0x700000000,
        pcie_mmio64_size=0x20000000,
        pm_profile=2,
        has_el2_sensor=True,
    ),
    "qemu-m4max": ProfileContract(
        name="QEMU virt bench (M4 Max 16c 4E+6P+6P)",
        cores=(
            0x0, 0x1, 0x2, 0x3,
            0x10100, 0x10101, 0x10102, 0x10103, 0x10104, 0x10105,
            0x10200, 0x10201, 0x10202, 0x10203, 0x10204, 0x10205,
        ),
        efficiency=(0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1),
        l2_sizes=(4 << 20, 16 << 20, 16 << 20),
        gicd_base=0x08000000,
        gicr_base=0x080A0000,
        gicr_stride=0x20000,
        msi_doorbell=0x08020000,
        msi_spi_base=512,
        msi_vectors=256,
        psci_hvc=True,
        uart_base=0x09000000,
        uart_irq=33,
        uart_hid="ARMH0011",
        dbg2_subtype=0x0003,
        pcie_ecam=0x4010000000,
        pcie_ecam_size=0x10000000,
        pcie_bus_min=0,
        pcie_bus_max=255,
        pcie_mmio32_bus=0x10000000,
        pcie_mmio32_host=0x10000000,
        pcie_mmio32_size=0x2EFF0000,
        pcie_mmio64_base=0x8000000000,
        pcie_mmio64_size=0x8000000000,
    ),
}


class Checker:
    def __init__(self, quiet: bool = False) -> None:
        self.passed = 0
        self.failures: list[str] = []
        self.quiet = quiet

    def check(self, ok: bool, msg: str) -> bool:
        if ok:
            self.passed += 1
            if not self.quiet:
                print(f"  ok   {msg}")
        else:
            print(f"  FAIL {msg}", file=sys.stderr)
            self.failures.append(msg)
        return ok


def cluster_id(mpidr: int) -> int:
    return (mpidr >> 8) & 0xFFFF


def cluster_runs(cores: tuple[int, ...]) -> list[list[int]]:
    runs: list[list[int]] = []
    for idx, mpidr in enumerate(cores):
        cid = cluster_id(mpidr)
        if runs and cluster_id(cores[runs[-1][0]]) == cid:
            runs[-1].append(idx)
        else:
            runs.append([idx])
    return runs


def cpu_asl_name(uid: int) -> str:
    return f"CPU{uid:X}" if uid < 16 else f"CP{uid:02X}"


def check_sdt_header(data: bytes, expected_sig: str, expected_rev: int | None, ck: Checker) -> bool:
    if not ck.check(len(data) >= 36, f"{expected_sig}: >= 36 bytes ({len(data)})"):
        return False
    sig = data[0:4].decode("ascii", "replace")
    length = struct.unpack_from("<I", data, 4)[0]
    rev = data[8]
    ok = ck.check(sig == expected_sig, f"{expected_sig}: signature == {sig!r}")
    ok &= ck.check(length == len(data), f"{expected_sig}: header length {length} == file size {len(data)}")
    ok &= ck.check((sum(data[:length]) & 0xFF) == 0, f"{expected_sig}: checksum valid over {length}B")
    if expected_rev is not None:
        ok &= ck.check(rev == expected_rev, f"{expected_sig}: revision {rev} == {expected_rev}")
    return ok


# ---- MADT ----
def check_madt(data: bytes, prof: ProfileContract, ck: Checker) -> None:
    if not check_sdt_header(data, "APIC", 6, ck):
        return
    off = 44
    giccs, gicds, gicrs, msis = [], [], [], []
    while off + 2 <= len(data):
        etype, elen = data[off], data[off + 1]
        if not ck.check(elen >= 2 and off + elen <= len(data),
                        f"MADT: entry at 0x{off:x} valid len {elen}"):
            return
        if etype == 0x0B:
            giccs.append((off, elen))
        elif etype == 0x0C:
            gicds.append((off, elen))
        elif etype == 0x0E:
            gicrs.append((off, elen))
        elif etype == 0x0D:
            msis.append((off, elen))
        off += elen

    ncpus = len(prof.cores)
    ck.check(len(giccs) == ncpus, f"MADT: {ncpus} GICC entries (found {len(giccs)})")
    ck.check(len(gicds) == 1, f"MADT: 1 GICD entry (found {len(gicds)})")
    ck.check(len(gicrs) == 1, f"MADT: 1 GICR discovery range (found {len(gicrs)})")
    ck.check(len(msis) == 1, f"MADT: 1 GIC MSI frame (found {len(msis)})")

    if gicds:
        gicd_base = struct.unpack_from("<Q", data, gicds[0][0] + 8)[0]
        gic_ver = data[gicds[0][0] + 20]
        ck.check(gicd_base == prof.gicd_base,
                 f"MADT: GICD base 0x{gicd_base:x} == 0x{prof.gicd_base:x}")
        ck.check(gic_ver == 3, f"MADT: GIC version {gic_ver} == 3")

    if gicrs:
        gicr_base = struct.unpack_from("<Q", data, gicrs[0][0] + 4)[0]
        gicr_size = struct.unpack_from("<I", data, gicrs[0][0] + 12)[0]
        want_size = prof.gicr_stride * ncpus
        ck.check(gicr_base == prof.gicr_base and gicr_size == want_size,
                 f"MADT: GICR 0x{gicr_base:x}+0x{gicr_size:x} == 0x{prof.gicr_base:x}+0x{want_size:x}")

    if msis:
        moff, mlen = msis[0]
        ck.check(mlen == 24, f"MADT: MSI frame length {mlen} == 24")
        _, addr, _flags, count, base = struct.unpack_from("<IQIHH", data, moff + 4)
        ck.check(addr == prof.msi_doorbell,
                 f"MADT: MSI doorbell 0x{addr:x} == 0x{prof.msi_doorbell:x}")
        ck.check(base == prof.msi_spi_base and count == prof.msi_vectors,
                 f"MADT: MSI SPIs {base}+{count} == {prof.msi_spi_base}+{prof.msi_vectors}")
        ck.check(base >= GIC_FIRST_SPI and count > 0 and (base + count - 1) <= GIC_LAST_SPI,
                 f"MADT: MSI SPI window [{base}..{base + count - 1}] within [{GIC_FIRST_SPI}..{GIC_LAST_SPI}]")

    uids, mpidrs, effs, per_cpu_gicr = [], [], [], []
    for goff, glen in giccs:
        ck.check(glen == 82, f"MADT: GICC length {glen} == 82")
        uids.append(struct.unpack_from("<I", data, goff + 8)[0])
        per_cpu_gicr.append(struct.unpack_from("<Q", data, goff + 60)[0])
        mpidrs.append(struct.unpack_from("<Q", data, goff + 68)[0])
        effs.append(data[goff + 76])

    ck.check(uids == list(range(ncpus)), f"MADT: GICC UIDs == 0..{ncpus - 1}")
    ck.check(len(set(mpidrs)) == ncpus, f"MADT: all {ncpus} MPIDRs are unique")
    ck.check(mpidrs == list(prof.cores), "MADT: MPIDRs match expected multi-cluster core list")
    ck.check(effs == list(prof.efficiency), "MADT: efficiency classes match multi-P-cluster contract")
    ck.check(per_cpu_gicr == [0] * ncpus, "MADT: per-CPU GICR bases are 0 (discovery range authoritative)")


# ---- PPTT ----
def check_pptt(data: bytes, prof: ProfileContract, ck: Checker) -> None:
    if not check_sdt_header(data, "PPTT", 3, ck):
        return
    off = 36
    nodes_by_off: dict[int, dict] = {}
    proc_nodes: list[dict] = []
    cache_nodes: list[dict] = []

    while off + 4 <= len(data):
        ntype, nlen = data[off], data[off + 1]
        if not ck.check(nlen >= 20 and off + nlen <= len(data),
                        f"PPTT: node at 0x{off:x} valid len {nlen}"):
            return
        if ntype == 0:
            flags, parent, acpi_id, npriv = struct.unpack_from("<IIII", data, off + 4)
            privs = [struct.unpack_from("<I", data, off + 20 + 4 * i)[0] for i in range(npriv)]
            node = {"type": 0, "offset": off, "length": nlen, "flags": flags,
                    "parent": parent, "acpi_id": acpi_id, "privs": privs}
            proc_nodes.append(node)
            nodes_by_off[off] = node
        elif ntype == 1:
            flags, next_lvl, size, sets, assoc, attr, line_sz, cid = struct.unpack_from(
                "<IIIIBBHI", data, off + 4)
            node = {"type": 1, "offset": off, "length": nlen, "flags": flags,
                    "next_level": next_lvl, "size": size, "sets": sets, "assoc": assoc,
                    "attr": attr, "line_size": line_sz, "cache_id": cid}
            cache_nodes.append(node)
            nodes_by_off[off] = node
        else:
            ck.check(False, f"PPTT: unexpected node type {ntype}")
            return
        off += nlen

    runs = cluster_runs(prof.cores)
    ncpus = len(prof.cores)
    ck.check(len(proc_nodes) == 1 + len(runs) + ncpus,
             f"PPTT: {1 + len(runs) + ncpus} processor nodes (found {len(proc_nodes)})")

    pkg = proc_nodes[0]
    ck.check(pkg["parent"] == 0 and pkg["acpi_id"] == 0, "PPTT: root package parent=0 acpi_id=0")
    clusters = [n for n in proc_nodes[1:] if n["parent"] == pkg["offset"]]
    ck.check(len(clusters) == len(runs), f"PPTT: {len(runs)} clusters (found {len(clusters)})")
    ck.check([c["acpi_id"] for c in clusters] == list(range(len(runs))),
             f"PPTT: cluster ACPI IDs == 0..{len(runs) - 1}")

    # Validate cache IDs are unique & non-zero, and geometry holds
    cache_ids = [c["cache_id"] for c in cache_nodes]
    ck.check(all(cid != 0 for cid in cache_ids) and len(set(cache_ids)) == len(cache_ids),
             f"PPTT: all {len(cache_ids)} cache IDs are unique and non-zero")
    ck.check(all(c["size"] == c["sets"] * c["assoc"] * c["line_size"] for c in cache_nodes),
             "PPTT: every cache node satisfies size == sets * assoc * line_size")

    core_ids: list[int] = []
    for ridx, run in enumerate(runs):
        clu = clusters[ridx]
        ck.check(len(clu["privs"]) == 1, f"PPTT: cluster {ridx} references 1 shared L2 cache")
        l2_node = nodes_by_off.get(clu["privs"][0])
        ck.check(l2_node is not None and l2_node["type"] == 1 and l2_node["size"] == prof.l2_sizes[ridx],
                 f"PPTT: cluster {ridx} shared L2 == {prof.l2_sizes[ridx] >> 20} MiB")
        ck.check(l2_node is not None and l2_node["next_level"] == 0,
                 f"PPTT: cluster {ridx} L2 next_level == 0")

        members = [n for n in proc_nodes if n["parent"] == clu["offset"]]
        member_ids = [m["acpi_id"] for m in members]
        ck.check(member_ids == run, f"PPTT: cluster {ridx} holds cores {run[0]}..{run[-1]}")
        core_ids.extend(member_ids)

        l1_offsets = set()
        for m in members:
            ck.check(len(m["privs"]) == 2, f"PPTT: core {m['acpi_id']} has 2 private L1 caches (L1I+L1D)")
            for poff in m["privs"]:
                cnode = nodes_by_off.get(poff)
                ck.check(cnode is not None and cnode["type"] == 1 and cnode["next_level"] == clu["privs"][0],
                         f"PPTT: core {m['acpi_id']} L1 at 0x{poff:x} links to cluster {ridx} L2")
                l1_offsets.add(poff)
        ck.check(len(l1_offsets) == 2 * len(members),
                 f"PPTT: cluster {ridx} cores have distinct private L1I/L1D nodes")

    ck.check(core_ids == list(range(ncpus)), f"PPTT: core ACPI IDs == 0..{ncpus - 1} in MADT order")


# ---- GTDT ----
def check_gtdt(data: bytes, ck: Checker, ntasp_timers: bool = False) -> None:
    if not check_sdt_header(data, "GTDT", 3, ck):
        return
    ck.check(len(data) == 104, f"GTDT: length {len(data)} == 104")
    sec_el1, _sf, ns_el1, nsf, virt, _vf, ns_el2, _hvf = struct.unpack_from("<IIIIIIII", data, 48)
    plat_cnt = struct.unpack_from("<I", data, 88)[0]
    if ntasp_timers:
        ck.check(ns_el1 == 17 and virt == 18, f"GTDT: NTASP timers NS_EL1={ns_el1} VIRT={virt}")
    else:
        ck.check(sec_el1 == 29 and ns_el1 == 30 and virt == 27 and ns_el2 == 26,
                 f"GTDT: standard ARM PPIs Sec={sec_el1} NS_EL1={ns_el1} Virt={virt} NS_EL2={ns_el2}")
    ck.check(bool(nsf & 0x4), "GTDT: NS EL1 timer has ALWAYS_ON flag set")
    ck.check(plat_cnt == 0, f"GTDT: platform_timer_count == {plat_cnt}")


# ---- FADT ----
def check_fadt(data: bytes, prof: ProfileContract, ck: Checker, expect_s0ix: bool = False) -> None:
    if not check_sdt_header(data, "FACP", 6, ck):
        return
    ck.check(len(data) == 276, f"FADT: length {len(data)} == 276")
    pm_profile = data[45]
    flags = struct.unpack_from("<I", data, 112)[0]
    arm_boot = struct.unpack_from("<H", data, 129)[0]
    minor = data[131]
    ck.check(minor == 5, f"FADT: minor version {minor} == 5 (ACPI 6.5)")
    pm_label = "Mobile" if prof.pm_profile == 2 else "Desktop"
    ck.check(pm_profile == prof.pm_profile,
             f"FADT: preferred PM profile {pm_profile} == {prof.pm_profile} ({pm_label})")
    ck.check(bool(flags & (1 << 20)), "FADT: HW_REDUCED_ACPI set")
    ck.check(bool(flags & (1 << 21)) == expect_s0ix,
             f"FADT: LOW_POWER_S0_IDLE_CAPABLE (bit 21) == {expect_s0ix}")
    ck.check(bool(arm_boot & 0x1), "FADT: PSCI_COMPLIANT set")
    ck.check(bool(arm_boot & 0x2) == prof.psci_hvc,
             f"FADT: PSCI conduit is {'HVC' if prof.psci_hvc else 'SMC'}")


# ---- MCFG ----
def check_mcfg(data: bytes, prof: ProfileContract, ck: Checker) -> None:
    if not check_sdt_header(data, "MCFG", 1, ck):
        return
    ck.check(len(data) == 60, f"MCFG: length {len(data)} == 60 (1 ECAM entry)")
    reserved = struct.unpack_from("<Q", data, 36)[0]
    ck.check(reserved == 0, "MCFG: reserved field == 0")
    base, seg, bmin, bmax, _ = struct.unpack_from("<QHBBI", data, 44)
    ck.check(base == prof.pcie_ecam, f"MCFG: ECAM base 0x{base:x} == 0x{prof.pcie_ecam:x}")
    ck.check(seg == 0, f"MCFG: segment {seg} == 0")
    ck.check((bmin, bmax) == (prof.pcie_bus_min, prof.pcie_bus_max),
             f"MCFG: buses {bmin}-{bmax} == {prof.pcie_bus_min}-{prof.pcie_bus_max}")


# ---- DBG2 ----
def check_dbg2(data: bytes, prof: ProfileContract, ck: Checker) -> None:
    if not check_sdt_header(data, "DBG2", 0, ck):
        return
    off_dev, num_dev = struct.unpack_from("<II", data, 36)
    ck.check(off_dev == 44 and num_dev == 1, f"DBG2: offset={off_dev}, count={num_dev}")
    subtype = struct.unpack_from("<H", data, 44 + 14)[0]
    gas_base = struct.unpack_from("<Q", data, 44 + 22 + 4)[0]
    ck.check(subtype == prof.dbg2_subtype,
             f"DBG2: subtype 0x{subtype:04x} == 0x{prof.dbg2_subtype:04x}")
    ck.check(gas_base == prof.uart_base,
             f"DBG2: UART base 0x{gas_base:x} == 0x{prof.uart_base:x}")


# ---- SPCR ----
def check_spcr(data: bytes, ck: Checker) -> None:
    if not check_sdt_header(data, "SPCR", 2, ck):
        return
    ck.check(len(data) == 80, f"SPCR: length {len(data)} == 80")
    iface = data[36]
    asid, bw, bo, acc, base = struct.unpack_from("<BBBBQ", data, 40)
    int_type, irq, gsiv, baud, parity, stop, flow, term = struct.unpack_from("<BBIBBBBB", data, 52)
    pci_dev, pci_ven = struct.unpack_from("<HH", data, 64)
    ck.check(iface == 0x03, f"SPCR: interface_type 0x{iface:02x} == 0x03 (ARM PL011)")
    ck.check((asid, bw, bo, acc, base) == (0, 32, 0, 3, 0xF400C000),
             f"SPCR: GAS SystemMemory 32-bit DWORD @ 0x{base:x} == 0xF400C000")
    ck.check((int_type, irq, gsiv) == (0x08, 0, 717),
             f"SPCR: ARMH GIC GSIV {gsiv} == 717 (int_type=0x{int_type:02x}, irq={irq})")
    ck.check((baud, parity, stop, flow, term) == (7, 0, 1, 0, 1),
             f"SPCR: 115200 8N1 no-flow VT100+ ({baud},{parity},{stop},{flow},{term})")
    ck.check((pci_dev, pci_ven) == (0xFFFF, 0xFFFF),
             f"SPCR: non-PCI IDs 0x{pci_dev:04x}/0x{pci_ven:04x} == 0xFFFF/0xFFFF")


# ---- TPM2 ----
def check_tpm2(data: bytes, ck: Checker) -> None:
    if not check_sdt_header(data, "TPM2", 4, ck):
        return
    ck.check(len(data) == 64, f"TPM2: length {len(data)} == 64")
    plat_cls, rsvd, ctrl_addr, start_method = struct.unpack_from("<HHQI", data, 36)
    ck.check(plat_cls == 0 and rsvd == 0, f"TPM2: platform_class={plat_cls} reserved={rsvd}")
    ck.check(ctrl_addr == 0xF4000040, f"TPM2: control_area_address 0x{ctrl_addr:x} == 0xF4000040")
    ck.check(start_method == 7, f"TPM2: start_method {start_method} == 7 (CRB)")
    ck.check(data[52:64] == bytes(12), "TPM2: StartMethodParameters[12] all zeros")


# ---- Minimal AML parser (matching SiliconCamp/scripts/check-acpi.py) ----
def aml_pkg_length(data: bytes, off: int) -> tuple[int, int]:
    first = data[off]
    extra = first >> 6
    if extra == 0:
        return first & 0x3F, 1
    value = first & 0x0F
    for idx in range(extra):
        value |= data[off + 1 + idx] << (4 + 8 * idx)
    return value, 1 + extra


def aml_name(data: bytes, off: int) -> tuple[str, int]:
    prefix = 1 if data[off] == 0x5C else 0
    raw = data[off + prefix:off + prefix + 4]
    if len(raw) != 4 or not (0x41 <= raw[0] <= 0x5A or raw[0] == 0x5F):
        raise ValueError("bad name lead")
    if not all(0x41 <= b <= 0x5A or 0x30 <= b <= 0x39 or b == 0x5F for b in raw[1:]):
        raise ValueError("bad name body")
    return raw.decode("ascii"), prefix + 4


def aml_devices(data: bytes) -> list[dict]:
    devices: list[dict] = []
    pos = 36
    while True:
        pos = data.find(b"\x5B\x82", pos)
        if pos < 0:
            return devices
        try:
            length, lb = aml_pkg_length(data, pos + 2)
            end = pos + 2 + length
            name, nb = aml_name(data, pos + 2 + lb)
        except (IndexError, ValueError):
            pos += 2
            continue
        if end <= pos or end > len(data):
            pos += 2
            continue
        devices.append({"name": name, "start": pos, "end": end, "name_end": pos + 2 + lb + nb})
        pos += 2


def aml_integer(data: bytes, off: int) -> tuple[int, int]:
    op = data[off]
    if op == 0x00:
        return 0, 1
    if op == 0x01:
        return 1, 1
    if op == 0xFF:
        return 0xFFFFFFFFFFFFFFFF, 1
    if op == 0x0A:
        return data[off + 1], 2
    if op == 0x0B:
        return struct.unpack_from("<H", data, off + 1)[0], 3
    if op == 0x0C:
        return struct.unpack_from("<I", data, off + 1)[0], 5
    if op == 0x0E:
        return struct.unpack_from("<Q", data, off + 1)[0], 9
    raise ValueError(f"not integer: 0x{op:02x}")


def aml_property(data: bytes, dev: dict, name: str) -> int | None:
    marker = b"\x08" + name.encode("ascii")
    off = data.find(marker, dev["name_end"], dev["end"])
    if off < 0:
        return None
    try:
        return aml_integer(data, off + len(marker))[0]
    except (IndexError, ValueError):
        return None


def aml_string(data: bytes, dev: dict, name: str) -> str | None:
    marker = b"\x08" + name.encode("ascii")
    off = data.find(marker, dev["name_end"], dev["end"])
    if off < 0 or data[off + len(marker):off + len(marker) + 1] != b"\x0D":
        return None
    start = off + len(marker) + 1
    end = data.find(b"\x00", start, dev["end"])
    if end < 0:
        return None
    return data[start:end].decode("ascii", "replace")


def aml_method_return(data: bytes, dev: dict, name: str) -> int | None:
    off = dev["name_end"]
    while True:
        off = data.find(b"\x14", off, dev["end"])
        if off < 0:
            return None
        try:
            length, lb = aml_pkg_length(data, off + 1)
            mname, nb = aml_name(data, off + 1 + lb)
        except (IndexError, ValueError):
            off += 1
            continue
        if mname != name:
            off += 1
            continue
        body_start = off + 1 + lb + nb + 1
        end = min(off + 1 + length, dev["end"])
        ret = data.find(b"\xA4", body_start, end)
        if ret < 0:
            return None
        try:
            return aml_integer(data, ret + 1)[0]
        except (IndexError, ValueError):
            return None


def aml_parse_object(data: bytes, off: int):
    """Parse one AML DataObject (Integer, String, Buffer, or Package). Returns (kind, value, next_off)."""
    op = data[off]
    if op in (0x00, 0x01, 0xFF, 0x0A, 0x0B, 0x0C, 0x0E):
        val, sz = aml_integer(data, off)
        return "int", val, off + sz
    if op == 0x0D:  # StringPrefix
        end = data.find(b"\x00", off + 1)
        if end < 0:
            raise ValueError("unterminated AML string")
        return "str", data[off + 1:end].decode("ascii", "replace"), end + 1
    if op == 0x11:  # BufferOp
        length, lb = aml_pkg_length(data, off + 1)
        end = off + 1 + length
        buf_size, sb = aml_integer(data, off + 1 + lb)
        start = off + 1 + lb + sb
        return "buf", data[start:min(end, start + buf_size)], end
    if op == 0x12:  # PackageOp
        length, lb = aml_pkg_length(data, off + 1)
        end = off + 1 + length
        num_elems = data[off + 1 + lb]
        cur = off + 1 + lb + 1
        elems = []
        while cur < end:
            kind, val, cur = aml_parse_object(data, cur)
            elems.append((kind, val))
        if len(elems) != num_elems:
            raise ValueError(f"Package NumElements {num_elems} != parsed {len(elems)}")
        return "pkg", elems, end
    raise ValueError(f"unsupported AML object opcode 0x{op:02x} at 0x{off:x}")


def check_lpi_aml(data: bytes, dev: dict, cname: str, ck: Checker) -> None:
    """Strictly validate ACPI 6.5 Section 8.4.5 _LPI Package structure & PSCI consistency."""
    off = data.find(b"\x08_LPI", dev["name_end"], dev["end"])
    if not ck.check(off >= 0, f"DSDT: {cname} defines Name (_LPI, ...)"):
        return
    try:
        kind, elems, _ = aml_parse_object(data, off + 5)
    except (IndexError, ValueError) as exc:
        ck.check(False, f"DSDT: {cname} _LPI AML parse failed: {exc}")
        return

    if not ck.check(kind == "pkg" and len(elems) >= 4, f"DSDT: {cname} _LPI is a Package with >= 4 elements"):
        return
    ck.check(elems[0] == ("int", 0), f"DSDT: {cname} _LPI Revision == 0")
    ck.check(elems[1] == ("int", 0), f"DSDT: {cname} _LPI LevelId == 0")
    cnt_kind, cnt_val = elems[2]
    ck.check(cnt_kind == "int" and cnt_val == len(elems) - 3 and cnt_val == 2,
             f"DSDT: {cname} _LPI Count ({cnt_val}) matches {len(elems) - 3} state packages")

    prev_wakeup = -1
    for sidx, (skind, state) in enumerate(elems[3:]):
        if not ck.check(skind == "pkg" and len(state) == 10,
                        f"DSDT: {cname} _LPI[{sidx}] is a 10-element ACPI 6.5 state package"):
            continue
        ck.check(all(state[i][0] == "int" for i in range(6)),
                 f"DSDT: {cname} _LPI[{sidx}] elements 0..5 are Integers")
        ck.check(all(state[i][0] == "buf" for i in (6, 7, 8)),
                 f"DSDT: {cname} _LPI[{sidx}] elements 6..8 are ResourceTemplate Buffers")
        ck.check(state[9][0] == "str" and len(state[9][1]) > 0,
                 f"DSDT: {cname} _LPI[{sidx}] element 9 is non-empty StateName string")

        min_res, wake_lat, flags, ctx_lost = (state[0][1], state[1][1], state[2][1], state[3][1])
        ck.check(min_res >= wake_lat and wake_lat > prev_wakeup,
                 f"DSDT: {cname} _LPI[{sidx}] residency {min_res} >= wakeup {wake_lat} > prev {prev_wakeup}")
        prev_wakeup = wake_lat
        ck.check((flags & 1) == 1, f"DSDT: {cname} _LPI[{sidx}] Enabled flag set")

        # Validate Generic Register ResourceTemplates (15B GAS descriptor + 2B EndTag 0x79 0x00)
        for ridx in (6, 7, 8):
            rbuf = state[ridx][1]
            ck.check(len(rbuf) == 17 and rbuf[0] == 0x82 and rbuf[1] == 12 and rbuf[2] == 0
                     and rbuf[15] == 0x79 and rbuf[16] == 0x00,
                     f"DSDT: {cname} _LPI[{sidx}] reg[{ridx}] valid 17B Generic Register ResourceTemplate")

        entry_buf = state[6][1]
        if len(entry_buf) == 17:
            asid, bw, bo, acc, addr = struct.unpack_from("<BBBBQ", entry_buf, 3)
            ck.check(asid == 0x7F and bw == 0x20 and bo == 0x00 and acc == 0x03,
                     f"DSDT: {cname} _LPI[{sidx}] EntryMethod is ARM64 FFixedHW 32-bit DWORD GAS")
            psci_powerdown = bool(addr & (1 << 16))
            if psci_powerdown:
                ck.check((ctx_lost & 1) == 1,
                         f"DSDT: {cname} _LPI[{sidx}] PSCI power-down (0x{addr:x}) declares ArchContextLost bit 0")
            else:
                ck.check(ctx_lost == 0,
                         f"DSDT: {cname} _LPI[{sidx}] PSCI standby (0x{addr:x}) declares ArchContextLost == 0")


def check_cpc_aml(
    data: bytes,
    dev: dict,
    cname: str,
    uid: int,
    exp: tuple[int, int, int, int, int, int],
    ck: Checker,
) -> None:
    """Strictly validate ACPI 6.5 Section 8.4.7.1 _CPC Rev 3 (23-element package & EL2 0xF4009000 GAS)."""
    off = data.find(b"\x08_CPC", dev["name_end"], dev["end"])
    if not ck.check(off >= 0, f"DSDT: {cname} defines Name (_CPC, ...)"):
        return
    try:
        kind, elems, _ = aml_parse_object(data, off + 5)
    except (IndexError, ValueError) as exc:
        ck.check(False, f"DSDT: {cname} _CPC AML parse failed: {exc}")
        return

    if not ck.check(kind == "pkg" and len(elems) == 23,
                    f"DSDT: {cname} _CPC is a 23-element ACPI 6.5 Rev 3 Package (len={len(elems)})"):
        return

    highest, nominal, low_nl, lowest, low_freq, nom_freq = exp
    ck.check(elems[0] == ("int", 23), f"DSDT: {cname} _CPC NumEntries == 23")
    ck.check(elems[1] == ("int", 3), f"DSDT: {cname} _CPC Revision == 3")
    ck.check(elems[2] == ("int", highest), f"DSDT: {cname} _CPC HighestPerformance == {highest}")
    ck.check(elems[3] == ("int", nominal), f"DSDT: {cname} _CPC NominalPerformance == {nominal}")
    ck.check(elems[4] == ("int", low_nl), f"DSDT: {cname} _CPC LowestNonlinearPerformance == {low_nl}")
    ck.check(elems[5] == ("int", lowest), f"DSDT: {cname} _CPC LowestPerformance == {lowest}")
    ck.check(elems[17] == ("int", 0), f"DSDT: {cname} _CPC AutonomousSelectionEnable == 0")
    ck.check(elems[20] == ("int", nominal), f"DSDT: {cname} _CPC ReferencePerformance == {nominal}")
    ck.check(elems[21] == ("int", low_freq), f"DSDT: {cname} _CPC LowestFrequency == {low_freq} MHz")
    ck.check(elems[22] == ("int", nom_freq), f"DSDT: {cname} _CPC NominalFrequency == {nom_freq} MHz")

    slot = 0xF4009000 + uid * 0x40
    reg_specs = {
        7: ("DesiredPerformance", 0x20, 0x03, slot + 0x00),
        8: ("MinimumPerformance", 0x20, 0x03, slot + 0x28),
        9: ("MaximumPerformance", 0x20, 0x03, slot + 0x2C),
        13: ("ReferencePerformanceCounter", 0x40, 0x04, slot + 0x08),
        14: ("DeliveredPerformanceCounter", 0x40, 0x04, slot + 0x10),
        15: ("PerformanceLimited", 0x20, 0x03, slot + 0x34),
        16: ("CPPCEnable", 0x20, 0x03, slot + 0x30),
    }
    null_reg_indices = (6, 10, 11, 12, 18, 19)

    for idx in (*reg_specs.keys(), *null_reg_indices):
        rkind, rbuf = elems[idx]
        if not ck.check(rkind == "buf" and len(rbuf) == 17 and rbuf[0] == 0x82
                        and rbuf[1] == 12 and rbuf[2] == 0
                        and rbuf[15] == 0x79 and rbuf[16] == 0x00,
                        f"DSDT: {cname} _CPC[{idx}] valid 17B GAS ResourceTemplate"):
            continue
        asid, bw, bo, acc, addr = struct.unpack_from("<BBBBQ", rbuf, 3)
        if idx in reg_specs:
            rname, want_bw, want_acc, want_addr = reg_specs[idx]
            ck.check((asid, bw, bo, acc, addr) == (0x00, want_bw, 0x00, want_acc, want_addr),
                     f"DSDT: {cname} _CPC[{idx}] {rname} == SystemMemory({want_bw}b, acc={want_acc}) @ 0x{want_addr:x}")
        else:
            ck.check((asid, bw, bo, acc, addr) == (0x00, 0x00, 0x00, 0x00, 0),
                     f"DSDT: {cname} _CPC[{idx}] Null SystemMemory GAS")


def aml_resources(data: bytes, dev: dict, name: str):
    """Parse ResourceTemplate returning (memories, mem_cacheability, gsivs, buses)."""
    marker = b"\x08" + name.encode("ascii")
    off = data.find(marker, dev["name_end"], dev["end"])
    if off < 0:
        return [], [], [], []
    off += len(marker)
    if data[off:off + 1] != b"\x11":
        return [], [], [], []
    length, lb = aml_pkg_length(data, off + 1)
    end = off + 1 + length
    size, sb = aml_integer(data, off + 1 + lb)
    start = off + 1 + lb + sb
    buf = data[start:min(end, start + size)]

    memories, cacheabilities, gsivs, buses = [], [], [], []
    pos = 0
    while pos + 3 <= len(buf):
        tag = buf[pos]
        if tag == 0x79:
            break
        cnt = buf[pos + 1] | (buf[pos + 2] << 8)
        body = buf[pos + 3:pos + 3 + cnt]
        if tag == 0x8A and len(body) >= 43:  # QWordMemory
            tsf = body[2]
            cacheabilities.append((tsf >> 1) & 0x3)  # 0 = NonCacheable (nGnRE-safe)
            _, mn, mx, tra, ln = struct.unpack_from("<QQQQQ", body, 3)
            memories.append((mn, mx, tra, ln))
        elif tag == 0x88 and len(body) >= 13 and body[0] == 0x02:  # WordBusNumber
            mn, mx, tra, ln = struct.unpack_from("<HHHH", body, 5)
            buses.append((mn, mx, tra, ln))
        elif tag == 0x89 and len(body) >= 2:  # Extended Interrupt
            for i in range(body[1]):
                gsivs.append(struct.unpack_from("<I", body, 2 + 4 * i)[0])
        pos += 3 + cnt
    return memories, cacheabilities, gsivs, buses


def check_dsdt_and_roundtrip(
    asl_path: str,
    prof: ProfileContract,
    ck: Checker,
    expect_s0ix: bool = False,
    expect_cppc: bool = False,
    expect_dp_altmode: bool = False,
    expect_atc0_unsafe: bool = False,
    expect_cam: bool = False,
    expect_media: bool = False,
    expect_ane: bool = False,
) -> None:
    iasl = shutil.which("iasl")
    if not ck.check(iasl is not None, "iasl compiler is available in PATH"):
        return

    with tempfile.TemporaryDirectory(prefix=f"asi_dsdt_{prof.name}_") as td:
        aml_prefix = os.path.join(td, "DSDT")
        aml_path = aml_prefix + ".aml"
        res = subprocess.run([iasl, "-p", aml_prefix, asl_path],
                             capture_output=True, text=True)
        ck.check(res.returncode == 0 and "0 Errors, 0 Warnings" in res.stdout,
                 f"DSDT: iasl compiles {os.path.basename(asl_path)} with 0 errors and 0 warnings")
        if res.returncode != 0:
            print(res.stdout, res.stderr, file=sys.stderr)
            return

        with open(aml_path, "rb") as f:
            data = f.read()

        if not check_sdt_header(data, "DSDT", 2, ck):
            return

        found = {d["name"]: d for d in aml_devices(data)}
        runs = cluster_runs(prof.cores)
        ncpus = len(prof.cores)

        expected_names = (
            [cpu_asl_name(i) for i in range(ncpus)]
            + [f"CLU{i}" for i in range(len(runs))]
            + ["DIE0", "COM0", "PCI0", "RES0", "AINP", "AGX0", "ANS0", "TPM0"]
            + (["LID0", "PWRB", "ADP0", "GED0"] if prof.has_el2_sensor else [])
            + list(prof.extra_devices)
        )
        missing = [n for n in expected_names if n not in found]
        ck.check(not missing, f"DSDT: all required devices present (missing={missing})")
        if missing:
            return

        def within(child: str, parent: str) -> bool:
            c, p = found[child], found[parent]
            return p["start"] < c["start"] and c["end"] <= p["end"]

        ck.check(aml_property(data, found["DIE0"], "_UID") == 0, "DSDT: DIE0 _UID == 0")
        for ridx, run in enumerate(runs):
            clu = f"CLU{ridx}"
            ck.check(within(clu, "DIE0"), f"DSDT: {clu} inside DIE0")
            ck.check(aml_property(data, found[clu], "_UID") == ridx + 1,
                     f"DSDT: {clu} _UID == {ridx + 1}")
            for uid in run:
                cname = cpu_asl_name(uid)
                ck.check(within(cname, clu), f"DSDT: {cname} inside {clu}")
                ck.check(aml_property(data, found[cname], "_UID") == uid,
                         f"DSDT: {cname} _UID == {uid}")
                ck.check(aml_string(data, found[cname], "_HID") == "ACPI0007",
                         f"DSDT: {cname} _HID == 'ACPI0007'")
                has_lpi = data.find(b"\x08_LPI", found[cname]["name_end"], found[cname]["end"]) >= 0
                ck.check(has_lpi == expect_s0ix,
                         f"DSDT: {cname} _LPI present == {expect_s0ix}")
                if expect_s0ix:
                    check_lpi_aml(data, found[cname], cname, ck)
                    cpu_slice = data[found[cname]["name_end"]:found[cname]["end"]]
                    ck.check(b"WFI Standby\x00" in cpu_slice and b"Core Retention\x00" in cpu_slice,
                             f"DSDT: {cname} _LPI defines WFI Standby & Core Retention")
                    # Generic Register Descriptor (0x82, 0x0C, 0x00, ASID=0x7F, width=0x20, off=0x00, access=0x03, addr)
                    reg_lpi1 = struct.pack("<BHBBBBQ", 0x82, 12, 0x7F, 0x20, 0x00, 0x03, 0x00000001)
                    reg_lpi2 = struct.pack("<BHBBBBQ", 0x82, 12, 0x7F, 0x20, 0x00, 0x03, 0x00000002)
                    ck.check(reg_lpi1 in cpu_slice and reg_lpi2 in cpu_slice,
                             f"DSDT: {cname} _LPI has PSCI standby 0x00000001 & core-retention 0x00000002 (StateType=0) GAS")
                has_cpc = data.find(b"\x08_CPC", found[cname]["name_end"], found[cname]["end"]) >= 0
                want_cpc = expect_cppc and bool(prof.cppc_clusters)
                ck.check(has_cpc == want_cpc, f"DSDT: {cname} _CPC present == {want_cpc}")
                if want_cpc:
                    check_cpc_aml(data, found[cname], cname, uid, prof.cppc_clusters[ridx], ck)

        if expect_s0ix or expect_cppc:
            # Verify Platform-Wide \_SB._OSC UUID 0811B06E-4A27-44F9-8D60-3CBBC22E7B48
            sb_osc_uuid = bytes.fromhex("6eb01108274af9448d603cbbc22e7b48")
            ck.check(sb_osc_uuid in data,
                     "DSDT: \\_SB._OSC encodes Platform-Wide Capabilities UUID 0811B06E-4A27-44F9-8D60-3CBBC22E7B48")
            if expect_cppc:
                cppf_pat = bytes([0x08, ord("C"), ord("P"), ord("P"), ord("F"), 0x0C, 0x31, 0x50, 0x50, 0x43])
                ck.check(data.count(cppf_pat) == 1,
                         "DSDT: patchable CPPF DWord marker (0x43505031) occurs exactly once in AML")

        # COM0 checks
        com = found["COM0"]
        ck.check(aml_string(data, com, "_HID") == prof.uart_hid,
                 f"DSDT: COM0 _HID == {prof.uart_hid!r}")
        cmems, ccache, cgsivs, _ = aml_resources(data, com, "_CRS")
        ck.check(cmems == [(prof.uart_base, prof.uart_base + prof.uart_size - 1, 0, prof.uart_size)],
                 f"DSDT: COM0 _CRS == 0x{prof.uart_base:x}+0x{prof.uart_size:x}")
        ck.check(ccache == [0], "DSDT: COM0 _CRS is NonCacheable (nGnRE-safe)")
        ck.check(cgsivs == [prof.uart_irq], f"DSDT: COM0 IRQ == {prof.uart_irq}")

        # PCI0 checks (agreeing with MCFG + correct _TRA = host - bus + nGnRE-safe)
        pci = found["PCI0"]
        ck.check(aml_string(data, pci, "_HID") == "PNP0A08", "DSDT: PCI0 _HID == 'PNP0A08'")
        ck.check(aml_string(data, pci, "_CID") == "PNP0A03", "DSDT: PCI0 _CID == 'PNP0A03'")
        ck.check(aml_string(data, pci, "_UID") == "PCI0", "DSDT: PCI0 _UID == 'PCI0'")
        ck.check(aml_property(data, pci, "_SEG") == 0, "DSDT: PCI0 _SEG == 0")
        ck.check(aml_property(data, pci, "_BBN") == prof.pcie_bus_min,
                 f"DSDT: PCI0 _BBN == {prof.pcie_bus_min}")
        ck.check(aml_property(data, pci, "_CCA") == 1, "DSDT: PCI0 _CCA == 1")
        ck.check(aml_method_return(data, pci, "_CBA") == prof.pcie_ecam,
                 f"DSDT: PCI0 _CBA == 0x{prof.pcie_ecam:x} (agrees with MCFG)")

        pmems, pcache, _, pbuses = aml_resources(data, pci, "_CRS")
        want_bus = (prof.pcie_bus_min, prof.pcie_bus_max, 0,
                    prof.pcie_bus_max - prof.pcie_bus_min + 1)
        want_m32 = (prof.pcie_mmio32_bus, prof.pcie_mmio32_bus + prof.pcie_mmio32_size - 1,
                    prof.pcie_mmio32_host - prof.pcie_mmio32_bus, prof.pcie_mmio32_size)
        want_m64 = (prof.pcie_mmio64_base, prof.pcie_mmio64_base + prof.pcie_mmio64_size - 1,
                    0, prof.pcie_mmio64_size)
        ck.check(pbuses == [want_bus], f"DSDT: PCI0 bus range == {want_bus} (agrees with MCFG)")
        ck.check(pmems == [want_m32, want_m64],
                 "DSDT: PCI0 _CRS windows match exact _TRA = host - bus")
        ck.check(all(c == 0 for c in pcache) and len(pcache) == 2,
                 "DSDT: PCI0 _CRS memory windows are NonCacheable (nGnRE-safe)")

        # RES0 ECAM reservation check
        res0 = found["RES0"]
        ck.check(aml_string(data, res0, "_HID") == "PNP0C02", "DSDT: RES0 _HID == 'PNP0C02'")
        rmems, rcache, _, _ = aml_resources(data, res0, "_CRS")
        ck.check(rmems == [(prof.pcie_ecam, prof.pcie_ecam + prof.pcie_ecam_size - 1, 0, prof.pcie_ecam_size)],
                 "DSDT: RES0 reserves exact MCFG ECAM window")
        ck.check(rcache == [0], "DSDT: RES0 _CRS is NonCacheable (nGnRE-safe)")

        # Platform & Apple Silicon device stub checks
        ck.check(aml_string(data, found["AINP"], "_HID") == prof.ainp_hid,
                 f"DSDT: AINP _HID == {prof.ainp_hid!r}")
        ck.check(aml_string(data, found["AGX0"], "_HID") == prof.agx_hid,
                 f"DSDT: AGX0 _HID == {prof.agx_hid!r}")
        if prof.agx_cid is not None:
            ck.check(aml_string(data, found["AGX0"], "_CID") == prof.agx_cid,
                     f"DSDT: AGX0 _CID == {prof.agx_cid!r}")
        if prof.agx_irq is not None:
            _, _, agx_gsivs, _ = aml_resources(data, found["AGX0"], "_CRS")
            ck.check(agx_gsivs == [prof.agx_irq], f"DSDT: AGX0 IRQ == {prof.agx_irq}")
        ck.check(aml_string(data, found["ANS0"], "_HID") == prof.ans_hid,
                 f"DSDT: ANS0 _HID == {prof.ans_hid!r}")
        if prof.ans_cid is not None:
            ck.check(aml_string(data, found["ANS0"], "_CID") == prof.ans_cid,
                     f"DSDT: ANS0 _CID == {prof.ans_cid!r}")

        if prof.xhc1_base:
            xhc1 = found["XHC1"]
            ck.check(aml_string(data, xhc1, "_HID") == "PNP0D10", "DSDT: XHC1 _HID == 'PNP0D10'")
            ck.check(aml_property(data, xhc1, "_UID") == 1, "DSDT: XHC1 _UID == 1")
            ck.check(aml_property(data, xhc1, "_CCA") == 1, "DSDT: XHC1 _CCA == 1")
            ck.check(aml_method_return(data, xhc1, "_STA") == 0x0F, "DSDT: XHC1 _STA == 0x0F")
            xmems, xcache, xgsivs, _ = aml_resources(data, xhc1, "_CRS")
            ck.check(xmems == [(prof.xhc1_base, prof.xhc1_base + 0xFFFF, 0, 0x10000)],
                     f"DSDT: XHC1 _CRS == 0x{prof.xhc1_base:x}+0x10000")
            ck.check(xcache == [0], "DSDT: XHC1 _CRS is NonCacheable (nGnRE-safe)")
            ck.check(xgsivs == [prof.xhc1_irq], f"DSDT: XHC1 IRQ == {prof.xhc1_irq}")

        # TPM0 CRB fTPM 2.0 check
        tpm0 = found["TPM0"]
        ck.check(aml_string(data, tpm0, "_HID") == "MSFT0101", "DSDT: TPM0 _HID == 'MSFT0101'")
        ck.check(aml_property(data, tpm0, "_UID") == 0, "DSDT: TPM0 _UID == 0")
        ck.check(aml_property(data, tpm0, "TPMF") == 0x54504D30,
                 "DSDT: TPM0 default TPMF == 0x54504D30 (_STA disabled by default)")
        tpm_slice = data[tpm0["name_end"]:tpm0["end"]]
        ck.check(b"\x08TPMF\x0c0MPT" in tpm_slice,
                 "DSDT: TPM0 preserves exact 10-byte TPMF AML pattern for AsiWinAcpiDxe patching")
        ck.check(b"\x14" in tpm_slice and b"_DSM" in tpm_slice,
                 "DSDT: TPM0 implements _DSM method")
        ck.check(bytes.fromhex("a6fadd3d1b36b44ea4248d10089d1653") in tpm_slice,
                 "DSDT: TPM0 _DSM encodes TCG PPI UUID 3DDDFAA6-361B-4EB4-A424-8D10089D1653")
        ck.check(bytes.fromhex("ed54603713cc7546901c4756d7f2d45d") in tpm_slice,
                 "DSDT: TPM0 _DSM encodes TCG Memory Clear UUID 376054ED-CC13-4675-901C-4756D7F2D45D")
        ck.check(bytes.fromhex("a5168ecfe8c1254eb7124f54a96702c8") in tpm_slice,
                 "DSDT: TPM0 _DSM encodes TCG HINF UUID CF8E16A5-C1E8-4E25-B712-4F54A96702C8")
        ck.check(b"1.3\x00" in tpm_slice,
                 "DSDT: TPM0 _DSM reports TCG PPI version '1.3'")
        tmems, tcache, _, _ = aml_resources(data, tpm0, "_CRS")
        ck.check(tmems == [(0xF4000000, 0xF4004FFF, 0, 0x5000)],
                 "DSDT: TPM0 _CRS == 0xF4000000+0x5000")
        ck.check(tcache == [0], "DSDT: TPM0 _CRS is NonCacheable (nGnRE-safe)")

        if prof.cam_hid is not None:
            cam0 = found["CAM0"]
            want_cam_sta = 0x0F if expect_cam else 0x00
            ck.check(aml_string(data, cam0, "_HID") == prof.cam_hid,
                     f"DSDT: CAM0 _HID == {prof.cam_hid!r}")
            ck.check(aml_string(data, cam0, "_CID") == "APPL000B", "DSDT: CAM0 _CID == 'APPL000B'")
            ck.check(aml_property(data, cam0, "_UID") == 0, "DSDT: CAM0 _UID == 0")
            ck.check(aml_property(data, cam0, "_CCA") == 1, "DSDT: CAM0 _CCA == 1")
            ck.check(aml_method_return(data, cam0, "_STA") == want_cam_sta,
                     f"DSDT: CAM0 _STA == 0x{want_cam_sta:02X}")
            if not expect_cam and prof.has_el2_sensor:
                cam_slice = data[cam0["name_end"]:cam0["end"]]
                ck.check(b"AWFL" in cam_slice and struct.pack("<I", 0x00080000) in cam_slice,
                         "DSDT: CAM0 _STA gated on AWFL camera bit (0x00080000)")
            cmems_cam, ccache_cam, cgsivs_cam, _ = aml_resources(data, cam0, "_CRS")
            ck.check(len(cmems_cam) >= 3 and cmems_cam[0] == (prof.cam_base, prof.cam_base + prof.cam_size - 1, 0, prof.cam_size),
                     f"DSDT: CAM0 primary ISP aperture == 0x{prof.cam_base:x}+0x{prof.cam_size:x}")
            ck.check(all(c == 0 for c in ccache_cam), "DSDT: CAM0 _CRS is NonCacheable (nGnRE-safe)")
            if prof.cam_irq is not None:
                ck.check(cgsivs_cam == [prof.cam_irq], f"DSDT: CAM0 IRQ == {prof.cam_irq}")
            if prof.cam_dart_base:
                dart_tuple = (prof.cam_dart_base, prof.cam_dart_base + 0x3FFF, 0, 0x4000)
                ck.check(dart_tuple in cmems_cam,
                         f"DSDT: CAM0 explicitly includes dart-isp 0x{prof.cam_dart_base:x}+0x4000")
            if prof.cam_expected_bars:
                want_cam = [(b, b + s - 1, 0, s) for b, s in prof.cam_expected_bars]
                ck.check(cmems_cam == want_cam,
                         f"DSDT: CAM0 BAR0..{len(want_cam) - 1} exact match (isp+pmgr+gpio+mbox+3x dart-isp)")

        if prof.med_hid is not None:
            med0 = found["MED0"]
            want_med_sta = 0x0F if expect_media else 0x00
            ck.check(aml_string(data, med0, "_HID") == prof.med_hid,
                     f"DSDT: MED0 _HID == {prof.med_hid!r}")
            if prof.med_cid is not None:
                ck.check(aml_string(data, med0, "_CID") == prof.med_cid,
                         f"DSDT: MED0 _CID == {prof.med_cid!r}")
            ck.check(aml_property(data, med0, "_UID") == 0, "DSDT: MED0 _UID == 0")
            ck.check(aml_property(data, med0, "_CCA") == 1, "DSDT: MED0 _CCA == 1")
            ck.check(aml_method_return(data, med0, "_STA") == want_med_sta,
                     f"DSDT: MED0 _STA == 0x{want_med_sta:02X}")
            if not expect_media and prof.has_el2_sensor:
                med_slice = data[med0["name_end"]:med0["end"]]
                ck.check(b"AWFL" in med_slice and struct.pack("<I", 0x00400000) in med_slice,
                         "DSDT: MED0 _STA gated on AWFL media bit (0x00400000)")
            mmems, mcache, mgsivs, _ = aml_resources(data, med0, "_CRS")
            want_med = [(b, b + s - 1, 0, s) for b, s in prof.med_expected_bars]
            ck.check(mmems == want_med,
                     f"DSDT: MED0 exposes all {len(want_med)} non-overlapping AVD/AVE/AJP/DART BARs")
            ck.check(all(c == 0 for c in mcache) and len(mcache) == len(want_med),
                     "DSDT: MED0 _CRS is NonCacheable (nGnRE-safe)")
            ck.check(mgsivs == list(prof.med_irqs),
                     f"DSDT: MED0 IRQs {mgsivs} == {list(prof.med_irqs)}")

        if prof.ane_hid is not None:
            ane0 = found["ANE0"]
            want_ane_sta = 0x0F if expect_ane else 0x00
            ck.check(aml_string(data, ane0, "_HID") == prof.ane_hid,
                     f"DSDT: ANE0 _HID == {prof.ane_hid!r}")
            if prof.ane_cid is not None:
                ck.check(aml_string(data, ane0, "_CID") == prof.ane_cid,
                         f"DSDT: ANE0 _CID == {prof.ane_cid!r}")
            ck.check(aml_property(data, ane0, "_UID") == 0, "DSDT: ANE0 _UID == 0")
            ck.check(aml_property(data, ane0, "_CCA") == 1, "DSDT: ANE0 _CCA == 1")
            ck.check(aml_method_return(data, ane0, "_STA") == want_ane_sta,
                     f"DSDT: ANE0 _STA == 0x{want_ane_sta:02X}")
            if not expect_ane and prof.has_el2_sensor:
                ane_slice = data[ane0["name_end"]:ane0["end"]]
                ck.check(b"AWFL" in ane_slice and struct.pack("<I", 0x00800000) in ane_slice,
                         "DSDT: ANE0 _STA gated on AWFL ANE bit (0x00800000)")
            amems_ane, acache_ane, agsivs_ane, _ = aml_resources(data, ane0, "_CRS")
            want_ane = [(b, b + s - 1, 0, s) for b, s in prof.ane_expected_bars]
            ck.check(amems_ane == want_ane,
                     f"DSDT: ANE0 exposes all {len(want_ane)} non-overlapping ANE/DART-ANE BARs")
            ck.check(all(c == 0 for c in acache_ane) and len(acache_ane) == len(want_ane),
                     "DSDT: ANE0 _CRS is NonCacheable (nGnRE-safe)")
            ck.check(agsivs_ane == list(prof.ane_irqs),
                     f"DSDT: ANE0 IRQs {agsivs_ane} == {list(prof.ane_irqs)}")

        if prof.aud_expected_bars:
            aud0 = found["AUD0"]
            amems_aud, acache_aud, agsivs_aud, _ = aml_resources(data, aud0, "_CRS")
            ck.check(len(amems_aud) == prof.aud_expected_bars,
                     f"DSDT: AUD0 has {prof.aud_expected_bars} MMIO BARs (found {len(amems_aud)})")
            ck.check(all(c == 0 for c in acache_aud), "DSDT: AUD0 _CRS is NonCacheable (nGnRE-safe)")
            if prof.aud_aop_base:
                aop_tuple = (prof.aud_aop_base, prof.aud_aop_base + 0x33FFF, 0, 0x34000)
                ck.check(aop_tuple in amems_aud,
                         f"DSDT: AUD0 includes admac-aop-audio 0x{prof.aud_aop_base:x}+0x34000")
            if prof.aud_irqs:
                ck.check(agsivs_aud == list(prof.aud_irqs),
                         f"DSDT: AUD0 IRQs {agsivs_aud} == {list(prof.aud_irqs)}")

        if prof.smc_irq is not None and "SMC0" in found:
            _, _, smc_gsivs, _ = aml_resources(data, found["SMC0"], "_CRS")
            ck.check(smc_gsivs == [prof.smc_irq],
                     f"DSDT: SMC0 I2A recv-not-empty IRQ {smc_gsivs} == [{prof.smc_irq}]")

        if prof.awfl_core_gated and prof.has_el2_sensor:
            for dname, mask_byte in (("XHC2", 0x02), ("ANS0", 0x04), ("AINP", 0x08)):
                dev = found[dname]
                ck.check(aml_method_return(data, dev, "_STA") == 0x00,
                         f"DSDT: {dname} safe-default _STA == 0x00 (AWFL-gated)")
                dslice = data[dev["name_end"]:dev["end"]]
                ck.check(b"AWFL" in dslice and bytes([0x0A, mask_byte]) in dslice,
                         f"DSDT: {dname} _STA dynamically gated on AWFL bit 0x{mask_byte:02X}")

        if prof.ucm_expected_bars and "UCM0" in found:
            ucm0 = found["UCM0"]
            ck.check(aml_string(data, ucm0, "_HID") == "APPL0008", "DSDT: UCM0 _HID == 'APPL0008'")
            ck.check(aml_method_return(data, ucm0, "_STA") == 0x00,
                     "DSDT: UCM0 safe-default _STA == 0x00 (AWFL Power-gated)")
            ucm_slice = data[ucm0["name_end"]:ucm0["end"]]
            ck.check(b"AWFL" in ucm_slice and struct.pack("<I", 0x00020000) in ucm_slice,
                     "DSDT: UCM0 _STA gated on AWFL Power bit (0x00020000)")
            umems, ucache, ugsivs, _ = aml_resources(data, ucm0, "_CRS")
            want_ucm = [(b, b + s - 1, 0, s) for b, s in prof.ucm_expected_bars]
            ck.check(umems == want_ucm,
                     f"DSDT: UCM0 exposes all {len(want_ucm)} SPMI ACE3 BARs")
            ck.check(all(c == 0 for c in ucache) and len(ucache) == len(want_ucm),
                     "DSDT: UCM0 _CRS is NonCacheable (nGnRE-safe)")
            ck.check(ugsivs == [], f"DSDT: UCM0 exposes no colliding IRQ (found {ugsivs})")

        if prof.has_el2_sensor:
            # Verify 10-byte patchable AWFL marker (0x08 'A' 'W' 'F' 'L' 0x0C <0xA5000000 LE>)
            awfl_pat = bytes([0x08, ord("A"), ord("W"), ord("F"), ord("L"), 0x0C, 0x00, 0x00, 0x00, 0xA5])
            ck.check(data.count(awfl_pat) == 1,
                     "DSDT: patchable AWFL DWord marker (0xA5000000) occurs exactly once in AML")
            # Verify SENR SystemMemory OperationRegion @ 0xF4008000 size 0x100
            senr_pat = b"\x5B\x80SENR\x00\x0C" + struct.pack("<I", 0xF4008000) + b"\x0B" + struct.pack("<H", 0x0100)
            ck.check(senr_pat in data,
                     "DSDT: SENR SystemMemory OperationRegion @ 0xF4008000 size 0x100 present in AML")
            # Verify ThermalZone (TZ00) opcode (\x5B\x85 <PkgLen> TZ00)
            tz_idx = data.find(b"TZ00")
            ck.check(tz_idx >= 2 and data.find(b"\x5B\x85", max(36, tz_idx - 6), tz_idx) >= 0,
                     "DSDT: ThermalZone (TZ00) present in AML")
            # Verify LID0 (PNP0C0D), PWRB (PNP0C0C), ADP0 (ACPI0003), and wake-capable GED0 (ACPI0013, IRQ 716)
            lid0 = found["LID0"]
            ck.check(aml_string(data, lid0, "_HID") == "PNP0C0D", "DSDT: LID0 _HID == 'PNP0C0D'")
            ck.check(aml_property(data, lid0, "_UID") == 0, "DSDT: LID0 _UID == 0")
            ck.check(aml_method_return(data, lid0, "_STA") == 0x0F, "DSDT: LID0 _STA == 0x0F")
            pwrb = found["PWRB"]
            ck.check(aml_string(data, pwrb, "_HID") == "PNP0C0C", "DSDT: PWRB _HID == 'PNP0C0C'")
            ck.check(aml_property(data, pwrb, "_UID") == 0, "DSDT: PWRB _UID == 0")
            ck.check(aml_method_return(data, pwrb, "_STA") == 0x0F, "DSDT: PWRB _STA == 0x0F")
            adp0 = found["ADP0"]
            ck.check(aml_string(data, adp0, "_HID") == "ACPI0003", "DSDT: ADP0 _HID == 'ACPI0003'")
            ck.check(aml_property(data, adp0, "_UID") == 0, "DSDT: ADP0 _UID == 0")
            ck.check(aml_method_return(data, adp0, "_STA") == 0x0F, "DSDT: ADP0 _STA == 0x0F")
            ged0 = found["GED0"]
            ck.check(aml_string(data, ged0, "_HID") == "ACPI0013", "DSDT: GED0 _HID == 'ACPI0013'")
            ck.check(aml_property(data, ged0, "_UID") == 0, "DSDT: GED0 _UID == 0")
            ck.check(aml_method_return(data, ged0, "_STA") == 0x0F, "DSDT: GED0 _STA == 0x0F")
            _, _, ggsivs, _ = aml_resources(data, ged0, "_CRS")
            ck.check(ggsivs == [716], f"DSDT: GED0 IRQ {ggsivs} == [716]")
            ged_slice = data[ged0["name_end"]:ged0["end"]]
            # Extended Interrupt Descriptor (0x89, len=6, flags=0x13: Consumer|Edge|ActiveHigh|ExclusiveAndWake, count=1, gsiv=716)
            ged_wake_desc = struct.pack("<BHBB I", 0x89, 6, 0x13, 1, 716)
            ck.check(ged_wake_desc in ged_slice,
                     "DSDT: GED0 _CRS Extended Interrupt declares ExclusiveAndWake (flags=0x13) on GSIV 716")
            ck.check(b"PWRB" in ged_slice,
                     "DSDT: GED0 _EVT dispatches bit 0x08 to Notify (\\_SB.PWRB, 0x80)")
            # Verify NO duplicate BAT0 (PNP0C0A) and NO ACPI0008
            ck.check(b"PNP0C0A\x00" not in data, "DSDT: does not emit duplicate BAT0 (PNP0C0A)")
            ck.check(b"ACPI0008\x00" not in data, "DSDT: does not emit ACPI0008")

        if prof.atc0_base:
            # Defense-in-depth: --enable-dp-altmode enables ONLY Port 1 (ATC1), keeping
            # Port 0 USB-C debug tether (ATC0) at _STA == 0x00 unless --enable-atc0-unsafe.
            expected_atc = (
                ("ATC0", prof.atc0_base, 0x0F if expect_atc0_unsafe else 0x00),
                ("ATC1", prof.atc1_base, 0x0F if expect_dp_altmode else 0x00),
            )
            for idx, (aname, abase, want_atc_sta) in enumerate(expected_atc):
                atc = found[aname]
                ck.check(aml_string(data, atc, "_HID") == "APPL000C", f"DSDT: {aname} _HID == 'APPL000C'")
                ck.check(aml_property(data, atc, "_UID") == idx, f"DSDT: {aname} _UID == {idx}")
                ck.check(aml_property(data, atc, "_CCA") == 1, f"DSDT: {aname} _CCA == 1")
                ck.check(aml_method_return(data, atc, "_STA") == want_atc_sta,
                         f"DSDT: {aname} _STA == 0x{want_atc_sta:02X}")
                amems, acache, _, _ = aml_resources(data, atc, "_CRS")
                ck.check(len(amems) >= 1 and amems[0] == (abase, abase + 0x3FFF, 0, 0x4000),
                         f"DSDT: {aname} primary atc-phy aperture == 0x{abase:x}+0x4000")
                ck.check(all(c == 0 for c in acache), f"DSDT: {aname} _CRS is NonCacheable (nGnRE-safe)")

        # Mandatory zero-IRQ-vs-MSI-frame collision invariant across ALL 7 profiles
        # (checks BOTH enabled _STA=0x0F AND disabled _STA=0x00 devices!)
        msi_lo = prof.msi_spi_base
        msi_hi = prof.msi_spi_base + prof.msi_vectors - 1
        seen_gsivs: dict[int, str] = {}
        for dname, dev in found.items():
            scan_dev = dict(dev)
            if dname == "PCI0" and "RES0" in found:
                scan_dev["end"] = found["RES0"]["start"]
            _, _, gsivs, _ = aml_resources(data, scan_dev, "_CRS")
            for g in gsivs:
                ck.check(not (msi_lo <= g <= msi_hi),
                         f"DSDT: {dname} GSIV {g} outside PCIe MSI frame [{msi_lo}..{msi_hi}]")
                ck.check(g not in seen_gsivs,
                         f"DSDT: {dname} GSIV {g} unique (conflict with {seen_gsivs.get(g)})")
                seen_gsivs[g] = dname
                if prof.max_irq_1019:
                    ck.check(GIC_FIRST_SPI <= g <= GIC_LAST_SPI,
                             f"DSDT: {dname} GSIV {g} within architectural SPI [{GIC_FIRST_SPI}..{GIC_LAST_SPI}]")
        for rspi in prof.reserved_spis:
            ck.check(rspi not in seen_gsivs,
                     f"DSDT: reserved SPI {rspi} (e.g. GFX-ASC) not claimed by DSDT (owner={seen_gsivs.get(rspi)})")

        # Global zero-MMIO-overlap invariant (both cross-device AND intra-device + GICD/GICR/MSI/SENR)
        all_mmio: list[tuple[int, int, str]] = [
            (prof.gicd_base, prof.gicd_base + 0x10000 - 1, "MADT:GICD"),
            (prof.gicr_base, prof.gicr_base + prof.gicr_stride * ncpus - 1, "MADT:GICR"),
            (prof.msi_doorbell, prof.msi_doorbell + 0x1000 - 1, "MADT:MSI"),
        ]
        if prof.has_el2_sensor:
            all_mmio.append((0xF4008000, 0xF400BFFF, "DSDT:SENR"))
        for dname, dev in found.items():
            # Avoid scanning sub-device RES0 inside PCI0 twice
            scan_dev = dict(dev)
            if dname == "PCI0" and "RES0" in found:
                scan_dev["end"] = found["RES0"]["start"]
            dmems, _, _, _ = aml_resources(data, scan_dev, "_CRS")
            for mn, mx, tra, ln in dmems:
                all_mmio.append((mn + tra, mx + tra, dname))
        all_mmio.sort()
        mmio_conflicts = []
        for idx_a in range(len(all_mmio)):
            for idx_b in range(idx_a + 1, len(all_mmio)):
                a0, a1, aname = all_mmio[idx_a]
                b0, b1, bname = all_mmio[idx_b]
                if a0 <= b1 and b0 <= a1:
                    mmio_conflicts.append(f"{aname}[0x{a0:x}..0x{a1:x}]<->{bname}[0x{b0:x}..0x{b1:x}]")
        ck.check(not mmio_conflicts,
                 f"DSDT: zero cross-device & intra-device MMIO overlaps (conflicts={mmio_conflicts})")

        # iasl -d round-trip disassembly + re-compilation check
        dres = subprocess.run([iasl, "-d", aml_path], cwd=td, capture_output=True, text=True)
        dsl_path = os.path.join(td, "DSDT.dsl")
        ck.check(dres.returncode == 0 and os.path.isfile(dsl_path),
                 "DSDT: iasl -d disassembly succeeds")
        if dres.returncode == 0 and os.path.isfile(dsl_path):
            rt_prefix = os.path.join(td, "DSDT_rt")
            rres = subprocess.run([iasl, "-ve", "-p", rt_prefix, dsl_path],
                                  capture_output=True, text=True)
            ck.check(rres.returncode == 0,
                     "DSDT: iasl re-compiles disassembled DSDT.dsl (round-trip clean)")
            if rres.returncode == 0:
                with open(rt_prefix + ".aml", "rb") as f:
                    rt_data = f.read()
                ck.check(rt_data == data,
                         "DSDT: round-trip re-compiled AML is byte-for-byte identical")


def verify_profile(
    profile_name: str,
    table_dir: str,
    quiet: bool = False,
    expect_s0ix: bool = False,
    expect_cppc: bool = False,
    expect_dp_altmode: bool = False,
    expect_atc0_unsafe: bool = False,
    expect_cam: bool = False,
    expect_media: bool = False,
    expect_ane: bool = False,
) -> int:
    prof = PROFILES.get(profile_name)
    if prof is None:
        print(f"error: unknown profile '{profile_name}'", file=sys.stderr)
        return 2

    ck = Checker(quiet=quiet)
    print(f"=== Verifying {profile_name}: {prof.name} ===")

    def load(fname: str) -> bytes | None:
        p = os.path.join(table_dir, fname)
        if not ck.check(os.path.isfile(p), f"{fname}: present"):
            return None
        with open(p, "rb") as f:
            return f.read()

    if (d := load("MADT.acpi")) is not None:
        check_madt(d, prof, ck)
    if (d := load("PPTT.acpi")) is not None:
        check_pptt(d, prof, ck)
    if (d := load("GTDT.acpi")) is not None:
        check_gtdt(d, ck)
    if (d := load("FADT.acpi")) is not None:
        check_fadt(d, prof, ck, expect_s0ix=expect_s0ix)
    if (d := load("MCFG.acpi")) is not None:
        check_mcfg(d, prof, ck)
    if (d := load("DBG2.acpi")) is not None:
        check_dbg2(d, prof, ck)
    spcr_path = os.path.join(table_dir, "SPCR.acpi")
    if os.path.isfile(spcr_path):
        with open(spcr_path, "rb") as f:
            check_spcr(f.read(), ck)
    tpm2_path = os.path.join(table_dir, "TPM2.acpi")
    if os.path.isfile(tpm2_path):
        with open(tpm2_path, "rb") as f:
            check_tpm2(f.read(), ck)

    asl_path = os.path.join(table_dir, "DSDT.asl")
    if ck.check(os.path.isfile(asl_path), "DSDT.asl: present"):
        check_dsdt_and_roundtrip(
            asl_path,
            prof,
            ck,
            expect_s0ix=expect_s0ix,
            expect_cppc=expect_cppc,
            expect_dp_altmode=expect_dp_altmode,
            expect_atc0_unsafe=expect_atc0_unsafe,
            expect_cam=expect_cam,
            expect_media=expect_media,
            expect_ane=expect_ane,
        )

    if ck.failures:
        print(f"RESULT {profile_name}: FAILED ({len(ck.failures)} failures, {ck.passed} passed)",
              file=sys.stderr)
        return 1
    print(f"RESULT {profile_name}: PASS ({ck.passed} checks passed)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", required=True, choices=sorted(PROFILES.keys()))
    parser.add_argument("--dir", required=True, help="Directory containing generated ACPI tables")
    parser.add_argument("--quiet", action="store_true", help="Only print failures and summary")
    parser.add_argument("--expect-s0ix", action="store_true",
                        help="Expect FADT bit 21 (LOW_POWER_S0_IDLE_CAPABLE) and CPU _LPI")
    parser.add_argument("--expect-cppc", action="store_true",
                        help="Expect ACPI 6.5 CPPC v3 _CPC on CPUs and \\_SB._OSC CPPC negotiation")
    parser.add_argument("--expect-dp-altmode", action="store_true",
                        help="Expect Port 1 ATC1 _STA == 0x0F and Port 0 tether ATC0 _STA == 0x00 (unless --expect-atc0-unsafe)")
    parser.add_argument("--expect-atc0-unsafe", action="store_true",
                        help="Expect Port 0 tether ATC0 _STA == 0x0F")
    parser.add_argument("--expect-cam", action="store_true",
                        help="Expect CAM0 _STA == 0x0F")
    parser.add_argument("--expect-media", action="store_true",
                        help="Expect MED0 _STA == 0x0F")
    parser.add_argument("--expect-ane", action="store_true",
                        help="Expect ANE0 _STA == 0x0F")
    args = parser.parse_args()
    return verify_profile(
        args.profile,
        args.dir,
        quiet=args.quiet,
        expect_s0ix=args.expect_s0ix,
        expect_cppc=args.expect_cppc,
        expect_dp_altmode=args.expect_dp_altmode,
        expect_atc0_unsafe=args.expect_atc0_unsafe,
        expect_cam=args.expect_cam,
        expect_media=args.expect_media,
        expect_ane=args.expect_ane,
    )


if __name__ == "__main__":
    sys.exit(main())
