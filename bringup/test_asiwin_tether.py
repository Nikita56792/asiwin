#!/usr/bin/env python3
"""Comprehensive unit test suite for bringup/asiwin_tether.py."""
from __future__ import annotations

import ast
import hashlib
import json
import os
import struct
import sys
import tempfile
import types
import unittest
import zlib
from pathlib import Path

BRINGUP_DIR = Path(__file__).resolve().parent
if str(BRINGUP_DIR) not in sys.path:
    sys.path.insert(0, str(BRINGUP_DIR))

import asiwin_tether as tether  # noqa: E402


MOCK_PASS_T6041_LOG = """\
HV WIN vGIC: 16 CPUs, 42-bit PA, GICD=0x5000000000, GICR=0x5100000000 (stride=0x20000)
HV WIN PSCI: chip 0x6041 -> 16 CPUs (4E + 12P) in 3 cluster(s), cpu_start_off=0x88000
HV WIN VMID: guest Stage-2 VMID=1 active (VTTBR_EL2=0x10040000000), SPTM_EMULATION enabled
HV WIN MSI: pcie0 AIC 2071..2102 -> guest SPI 512..543
HV WIN PCIE: t6041 (0x6041) windows=3(+0 existing, 0 fail) darts=1/1 bypassed
HV WIN XHCI: t6041 (0x6041) ctrls=3/3 handed-off (skipped=0 fail=0)
[ASIWIN-ACPI] FADT installed (276 bytes, key 1)
[ASIWIN-ACPI] Installed MADT, PPTT, GTDT, FADT, DSDT (plus MCFG=60B, DBG2=92B) profile=t6041 cpus=16 clusters=3 L1/L2-PPTT=1556B psci=smc gicd=0x5000000000 gicr=0x5100000000
[ASIWIN-SMBIOS] Installed SMBIOS 3.0 (Types 0,1,2,3) product=Mac16,5 board=J616cAP
[VGIC-SELFTEST] ===== AsiWinPkg GICv3/vGIC Conformance Self-Test =====
vgic: [PASS] dist.intids: GICD_TYPER describes 288 INTIDs (ITLines=8)
vgic: [PASS] delivery.ppi: virtual timer PPI 27 delivered as INTID 27
vgic: summary: pass=53 fail=0 gap=0 skip=0 cores=16
[VGIC-SELFTEST] PASS (checks=53, gaps=0, cores=16, dist=0x5000000000, redist=0x5100000000)
[ASIWIN-RAMDISK] Registered RAM disk @ 0x10028000000 (735051776 bytes): Success
Loading files...
"""

MOCK_GAPS_LOG = """\
HV WIN vGIC: 8 CPUs, 36-bit PA, GICD=0xf00000000, GICR=0xf10000000 (stride=0x20000)
HV WIN PSCI: chip 0x8112 -> 8 CPUs (4E + 4P) in 2 cluster(s), cpu_start_off=0x34000
[ASIWIN-ACPI] Installed MADT, PPTT, GTDT, FADT, DSDT (plus MCFG=60B, DBG2=92B) profile=t8112 cpus=8 clusters=2 L1/L2-PPTT=900B psci=smc gicd=0xf00000000 gicr=0xf10000000
[ASIWIN-SMBIOS] Installed SMBIOS 3.0 (Types 0,1,2,3) product=Mac14,2 board=J413AP
vgic: [GAP ] dist.its: ITS optional gap
vgic: summary: pass=52 fail=0 gap=1 skip=0 cores=8
[VGIC-SELFTEST] PASS (checks=52, gaps=1, cores=8, dist=0xf00000000, redist=0xf10000000)
"""

MOCK_FAIL_SELFTEST_LOG = """\
HV WIN vGIC: 16 CPUs, 42-bit PA, GICD=0x5000000000, GICR=0x5100000000 (stride=0x20000)
[ASIWIN-ACPI] Installed MADT, PPTT, GTDT, FADT, DSDT (plus MCFG=60B, DBG2=92B) profile=t6041 cpus=16 clusters=3 L1/L2-PPTT=1556B psci=smc gicd=0x5000000000 gicr=0x5100000000
[ASIWIN-SMBIOS] Installed SMBIOS 3.0 (Types 0,1,2,3) product=Mac16,5 board=J616cAP
vgic: [FAIL] delivery.sgi: self-SGI 9 timed out
vgic: summary: pass=52 fail=1 gap=0 skip=0 cores=16
[VGIC-SELFTEST] FAIL (pass=52, fail=1, gap=0, cores=16)
"""

MOCK_FAIL_PANIC_LOG = """\
HV WIN vGIC: 16 CPUs, 42-bit PA, GICD=0x5000000000, GICR=0x5100000000 (stride=0x20000)
[ASIWIN-ACPI] Installed MADT, PPTT, GTDT, FADT, DSDT (plus MCFG=60B, DBG2=92B) profile=t6041 cpus=16 clusters=3 L1/L2-PPTT=1556B psci=smc gicd=0x5000000000 gicr=0x5100000000
[ASIWIN-SMBIOS] Installed SMBIOS 3.0 (Types 0,1,2,3) product=Mac16,5 board=J616cAP
[VGIC-SELFTEST] PASS (checks=53, gaps=0, cores=16, dist=0x5000000000, redist=0x5100000000)
[ASIWIN-RAMDISK] CRC-32 mismatch (got deadbeef, want 12345678)
*** STOP: 0x0000005C HAL_INITIALIZATION_FAILED
"""

MOCK_INCOMPLETE_LOG = """\
m1n1 v1.6.1 booting...
Initializing UART...
"""


class TestSafetyGuards(unittest.TestCase):
    def test_refuses_dev_file_paths(self) -> None:
        bad_paths = [
            "/dev/disk0",
            "/dev/rdisk0s1",
            "/dev/null",
            "/dev/zero",
            "/dev/cu.usbmodem1101",
            "//dev/disk2",
            "/dev/../dev/disk0",
        ]
        for p in bad_paths:
            with self.assertRaises(tether.SafetyError, msg=f"Should refuse {p}"):
                tether.assert_safe_file_path(p, "test")

    def test_refuses_symlink_to_dev(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            link = Path(td) / "sneaky_link"
            link.symlink_to("/dev/null")
            with self.assertRaises(tether.SafetyError):
                tether.assert_safe_file_path(link, "symlink test")

    def test_cli_refuses_dev_paths(self) -> None:
        rc = tether.main(["plan", "--soc", "t6041", "--out", "/dev/null"])
        self.assertEqual(rc, 2)
        rc2 = tether.main(["verdict", "--log", "/dev/disk0", "--no-bundle"])
        self.assertEqual(rc2, 2)

    def test_serial_device_allowlist(self) -> None:
        self.assertEqual(
            tether.assert_safe_serial_device("/dev/cu.usbmodem1101"),
            "/dev/cu.usbmodem1101",
        )
        for bad in (
            "/dev/disk0",
            "/dev/rdisk1",
            "/dev/null",
            "/dev/cu.debug-console",
            "/dev/cu.Bluetooth-Incoming-Port",
            "/dev/cu.disk0",
            "/tmp/fake_tty",
        ):
            with self.assertRaises(tether.SafetyError, msg=f"Should refuse serial {bad}"):
                tether.assert_safe_serial_device(bad)

    def test_m1n1_setup_ban(self) -> None:
        self.assertNotIn("m1n1.setup", sys.modules)
        tether.assert_no_m1n1_setup()
        dummy = types.ModuleType("m1n1.setup")
        sys.modules["m1n1.setup"] = dummy
        try:
            with self.assertRaises(tether.SafetyError):
                tether.assert_no_m1n1_setup()
        finally:
            sys.modules.pop("m1n1.setup", None)

    def test_check12_ast_zero_banned_imports_across_all_bringup_scripts(self) -> None:
        """Check 12: NEVER import m1n1.setup or m1n1.hw.pmu anywhere in bringup/*.py."""
        banned = {"m1n1.setup", "m1n1.hw.pmu"}
        py_files = sorted(BRINGUP_DIR.glob("*.py"))
        self.assertGreaterEqual(len(py_files), 8)
        for py_path in py_files:
            tree = ast.parse(py_path.read_text(encoding="utf-8"), filename=str(py_path))
            for node in ast.walk(tree):
                if isinstance(node, ast.Import):
                    for alias in node.names:
                        self.assertNotIn(alias.name, banned, f"Banned import in {py_path.name}: {alias.name}")
                        for b in banned:
                            self.assertFalse(
                                alias.name.startswith(b + "."),
                                f"Banned import in {py_path.name}: {alias.name}",
                            )
                elif isinstance(node, ast.ImportFrom):
                    mod = node.module or ""
                    self.assertNotIn(mod, banned, f"Banned from-import in {py_path.name}: {mod}")
                    for b in banned:
                        self.assertFalse(
                            mod.startswith(b + "."),
                            f"Banned from-import in {py_path.name}: {mod}",
                        )


class TestPreflight(unittest.TestCase):
    def test_preflight_valid_artifacts_and_sidecar(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            img = root / "winram.img"
            payload = b"WINRAM_TEST_DATA" * 64
            img.write_bytes(payload)
            digest = hashlib.sha256(payload).hexdigest()
            (root / "winram.img.sha256").write_text(f"{digest}  winram.img\n", encoding="utf-8")

            boot = root / "asiwin-t6041-boot.bin"
            boot.write_bytes(b"\x00" * tether.PAGE_16K + b"ASIBOOT0" + b"\x00" * 128)

            pc = root / "proxyclient"
            (pc / "m1n1").mkdir(parents=True)
            (pc / "m1n1" / "proxy.py").write_text("# mock proxy\n", encoding="utf-8")

            overrides = [
                {"name": "winram.img", "path": img, "check_sidecar": True},
                {"name": "asiwin-t6041-boot.bin", "path": boot, "check_asiboot": True},
            ]

            from unittest import mock

            with mock.patch.object(tether.importlib.util, "find_spec", return_value=object()):
                rep_offline = tether.run_preflight(
                    soc="t6041",
                    artifact_overrides=overrides,
                    m1n1_proxyclient_dir=pc,
                    ports_override=[],
                    require_usb=False,
                )
                self.assertTrue(rep_offline["ok"])
                self.assertTrue(rep_offline["ready_offline"])
                self.assertFalse(rep_offline["ready_for_tether"])
                self.assertEqual(rep_offline["artifacts"][0]["sidecar_status"], "match")
                self.assertTrue(rep_offline["artifacts"][1]["asiboot0_magic"])

                # Strict USB fails when no port attached
                rep_strict = tether.run_preflight(
                    soc="t6041",
                    artifact_overrides=overrides,
                    m1n1_proxyclient_dir=pc,
                    ports_override=[],
                    require_usb=True,
                )
                self.assertFalse(rep_strict["ok"])

                # Ready for tether when USB port is present
                rep_usb = tether.run_preflight(
                    soc="t6041",
                    artifact_overrides=overrides,
                    m1n1_proxyclient_dir=pc,
                    ports_override=[
                        {"device": "/dev/cu.usbmodem1101", "name": "cu.usbmodem1101", "likely_usb_serial": True}
                    ],
                    require_usb=True,
                )
                self.assertTrue(rep_usb["ok"])
                self.assertTrue(rep_usb["ready_for_tether"])

    def test_preflight_detects_missing_and_sidecar_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            img = root / "winram.img"
            img.write_bytes(b"A" * 4096)
            (root / "winram.img.sha256").write_text(("0" * 64) + "  winram.img\n", encoding="utf-8")

            pc = root / "proxyclient"
            (pc / "m1n1").mkdir(parents=True)
            (pc / "m1n1" / "proxy.py").write_text("# mock\n", encoding="utf-8")

            overrides = [
                {"name": "winram.img", "path": img, "check_sidecar": True},
                {"name": "missing.fd", "path": root / "missing.fd"},
            ]
            rep = tether.run_preflight(
                soc="t6041",
                artifact_overrides=overrides,
                m1n1_proxyclient_dir=pc,
                ports_override=[],
            )
            self.assertFalse(rep["ok"])
            self.assertFalse(rep["artifacts_ok"])
            self.assertEqual(rep["artifacts"][0]["status"], "sidecar-mismatch")
            self.assertEqual(rep["artifacts"][1]["status"], "missing")


class TestLoadPlanAndTrailer(unittest.TestCase):
    def test_plan_t6041_48gb_at_1tb_selftest_winram_trace(self) -> None:
        sample_img = b"GPT_RAMDISK_SECTOR_DATA!" * 1024  # 24 KiB, 512-byte aligned
        crc = zlib.crc32(sample_img) & 0xFFFFFFFF
        sha = hashlib.sha256(sample_img).hexdigest()

        for mode in ("selftest", "winram", "trace"):
            plan = tether.build_load_plan(
                "t6041",
                mode=mode,
                dram_gb=48,
                winram_bytes_override=len(sample_img) if mode == "winram" else None,
                winram_crc32_override=crc if mode == "winram" else None,
                winram_sha256_override=sha if mode == "winram" else None,
            )
            self.assertTrue(plan["ram_only"])
            self.assertEqual(plan["target"]["soc"], "T6041")
            self.assertEqual(plan["target"]["pa_bits"], 42)
            self.assertEqual(plan["target"]["sptm_mode"], "SPTM_EMULATION")
            self.assertEqual(plan["dram"]["base"], "0x10000000000")
            self.assertEqual(plan["dram"]["end"], "0x10c00000000")
            self.assertEqual(plan["dram"]["size_gb"], 48)
            self.assertEqual(plan["vgic_mmio"]["gicd_base"], "0x5000000000")

            # Verify every load region is 32 MiB aligned and inside 1 TiB..1 TiB+48 GiB
            for r in plan["regions"]:
                base = int(r["base"], 16)
                end = int(r["end"], 16)
                self.assertEqual(base % tether.STAGE2_BLOCK, 0, f"{r['name']} not 32 MiB aligned")
                self.assertGreaterEqual(base, 0x10000000000)
                self.assertLessEqual(end, 0x10C00000000)

            if mode == "winram":
                tr = plan["ramdisk_trailer"]
                self.assertIsNotNone(tr)
                self.assertEqual(tr["magic"], "WRAMDSK1")
                self.assertEqual(tr["image_bytes"], len(sample_img))
                self.assertEqual(tr["crc32"], f"0x{crc:08x}")
                self.assertEqual(tr["sha256"], sha)
            elif mode == "trace":
                names = [r["name"] for r in plan["regions"]]
                self.assertIn("hv_trace_ring", names)

        # Determinism check
        p1 = tether.build_load_plan("t6041", mode="selftest")
        p2 = tether.build_load_plan("t6041", mode="selftest")
        self.assertEqual(p1["plan_sha256"], p2["plan_sha256"])

    def test_plan_t8112_16gb_at_32gb(self) -> None:
        sample_img = b"\x55" * (2 * tether.MIB)
        crc = zlib.crc32(sample_img) & 0xFFFFFFFF
        sha = hashlib.sha256(sample_img).hexdigest()

        plan = tether.build_load_plan(
            "t8112",
            mode="winram",
            dram_gb=16,
            winram_bytes_override=len(sample_img),
            winram_crc32_override=crc,
            winram_sha256_override=sha,
        )
        self.assertEqual(plan["target"]["soc"], "T8112")
        self.assertEqual(plan["target"]["pa_bits"], 36)
        self.assertEqual(plan["target"]["cpus"], 8)
        self.assertEqual(plan["dram"]["base"], "0x800000000")
        self.assertEqual(plan["dram"]["end"], "0xc00000000")
        self.assertEqual(plan["dram"]["size_gb"], 16)
        self.assertEqual(plan["vgic_mmio"]["gicd_base"], "0xf00000000")
        for r in plan["regions"]:
            base = int(r["base"], 16)
            end = int(r["end"], 16)
            self.assertEqual(base % tether.STAGE2_BLOCK, 0)
            self.assertGreaterEqual(base, 0x800000000)
            self.assertLessEqual(end, 0xC00000000)

    def test_plan_t8132_mac16_13_16gb_and_t6040(self) -> None:
        sample_img = b"\xAA" * (2 * tether.MIB)
        crc = zlib.crc32(sample_img) & 0xFFFFFFFF
        sha = hashlib.sha256(sample_img).hexdigest()

        for mode in ("selftest", "winram", "trace"):
            plan = tether.build_load_plan(
                "t8132",
                mode=mode,
                dram_gb=16,
                winram_bytes_override=len(sample_img) if mode == "winram" else None,
                winram_crc32_override=crc if mode == "winram" else None,
                winram_sha256_override=sha if mode == "winram" else None,
            )
            self.assertEqual(plan["target"]["soc"], "T8132")
            self.assertEqual(plan["target"]["model"], "Mac16,13")
            self.assertEqual(plan["target"]["target_type"], "J715AP")
            self.assertEqual(plan["target"]["chip_id"], "0x8132")
            self.assertEqual(plan["target"]["pa_bits"], 42)
            self.assertEqual(plan["target"]["cpus"], 10)
            self.assertEqual(plan["target"]["clusters"], 2)
            self.assertEqual(plan["target"]["cpu_layout"], "6E+4P")
            self.assertEqual(plan["target"]["sptm_mode"], "SPTM_EMULATION")
            self.assertEqual(plan["target"]["display"], {"width": 2880, "height": 1864, "stride": 11520})
            self.assertEqual(plan["target"]["mmio"]["ans_asc"]["base"], "0x481600000")
            self.assertEqual(plan["target"]["mmio"]["ans_nvmmu"]["base"], "0x485cc0000")
            self.assertEqual(plan["target"]["mmio"]["ans_nvme"]["base"], "0x4c5cc0000")
            self.assertEqual(plan["target"]["mmio"]["sgx"]["base"], "0x300000000")
            self.assertEqual(plan["target"]["mmio"]["disp0"]["base"], "0x308000000")
            self.assertEqual(plan["target"]["mmio"]["dcp"]["base"], "0x30ae00000")
            self.assertEqual(plan["dram"]["base"], "0x10000000000")
            self.assertEqual(plan["dram"]["end"], "0x10400000000")
            self.assertEqual(plan["dram"]["size_gb"], 16)
            self.assertEqual(plan["vgic_mmio"]["gicd_base"], "0x5000000000")
            for r in plan["regions"]:
                base = int(r["base"], 16)
                end = int(r["end"], 16)
                self.assertEqual(base % tether.STAGE2_BLOCK, 0)
                self.assertGreaterEqual(base, 0x10000000000)
                self.assertLessEqual(end, 0x10400000000)

        plan_6040 = tether.build_load_plan("t6040", mode="selftest")
        self.assertEqual(plan_6040["target"]["soc"], "T6040")
        self.assertEqual(plan_6040["target"]["chip_id"], "0x6040")
        self.assertEqual(plan_6040["target"]["cpus"], 14)
        self.assertEqual(plan_6040["target"]["pa_bits"], 42)
        self.assertEqual(plan_6040["dram"]["size_gb"], 24)

    def test_wramdsk1_trailer_roundtrip_and_corruption_rejection(self) -> None:
        data = b"EFI PART" + (b"\xAB" * (4096 - 8))
        crc = zlib.crc32(data) & 0xFFFFFFFF
        sha = hashlib.sha256(data).hexdigest()

        trailer = tether.build_wramdsk1_trailer(len(data), crc, sha)
        self.assertEqual(len(trailer), 4096)
        self.assertEqual(trailer[:8], b"WRAMDSK1")
        unpacked_len, unpacked_crc = struct.unpack_from("<QI", trailer, 8)
        self.assertEqual(unpacked_len, len(data))
        self.assertEqual(unpacked_crc, crc)
        self.assertEqual(trailer[20:52], bytes.fromhex(sha))
        self.assertEqual(trailer[52:], b"\x00" * (4096 - 52))

        parsed = tether.verify_wramdsk1_trailer(
            trailer,
            expected_image_bytes=len(data),
            expected_crc32=crc,
            expected_sha256=sha,
        )
        self.assertEqual(parsed["crc32_int"], crc)

        # Corrupt CRC -> must reject
        with self.assertRaises(tether.SafetyError):
            tether.verify_wramdsk1_trailer(trailer, expected_crc32=crc ^ 1)

        # Corrupt magic -> must reject
        bad_magic = b"BADMAGIC" + trailer[8:]
        with self.assertRaises(tether.SafetyError):
            tether.verify_wramdsk1_trailer(bad_magic)

        # Corrupt zero padding -> must reject
        bad_pad = trailer[:-1] + b"\x01"
        with self.assertRaises(tether.SafetyError):
            tether.verify_wramdsk1_trailer(bad_pad)

        # Non-512-byte aligned image -> must reject
        with self.assertRaises(tether.SafetyError):
            tether.build_wramdsk1_trailer(1000, crc, sha)

    def test_overlap_and_bounds_rejection(self) -> None:
        dram_base = 0x10000000000
        dram_size = 48 * tether.GIB

        # 1. Pairwise overlap between two load blocks
        r1 = tether.MemoryRegion("a", dram_base + 0x20000000, 0x4000000, tether.STAGE2_BLOCK, "load")
        r2 = tether.MemoryRegion("b", dram_base + 0x22000000, 0x2000000, tether.STAGE2_BLOCK, "load")
        with self.assertRaises(tether.SafetyError) as ctx:
            tether.validate_load_map([r1, r2], dram_base=dram_base, dram_size=dram_size)
        self.assertIn("OVERLAP", str(ctx.exception))

        # 2. Overlap with reserved VRAM region
        vram = tether.MemoryRegion("vram", 0x10BD1474000, 0x72C4000, tether.PAGE_16K, "reserve")
        bad_vram = tether.MemoryRegion("uefi", 0x10BD0000000, 0x4000000, tether.STAGE2_BLOCK, "load")
        with self.assertRaises(tether.SafetyError) as ctx2:
            tether.validate_load_map(
                [bad_vram], dram_base=dram_base, dram_size=dram_size, avoid_regions=[vram]
            )
        self.assertIn("OVERLAP", str(ctx2.exception))

        # 3. Unaligned 32 MiB block
        unaligned = tether.MemoryRegion("uefi", dram_base + 0x20010000, 0x2000000, tether.STAGE2_BLOCK, "load")
        with self.assertRaises(tether.SafetyError) as ctx3:
            tether.validate_load_map([unaligned], dram_base=dram_base, dram_size=dram_size)
        self.assertIn("aligned", str(ctx3.exception))

        # 4. Out-of-DRAM bounds
        oob = tether.MemoryRegion("oob", dram_base + dram_size, 0x2000000, tether.STAGE2_BLOCK, "load")
        with self.assertRaises(tether.SafetyError) as ctx4:
            tether.validate_load_map([oob], dram_base=dram_base, dram_size=dram_size)
        self.assertIn("outside DRAM", str(ctx4.exception))


class TestVerdictAndBundles(unittest.TestCase):
    def test_verdict_pass_and_tamper_evident_bundle(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            log = root / "pass.log"
            log.write_text(MOCK_PASS_T6041_LOG, encoding="utf-8")

            rep = tether.judge_uart_log(log, soc="t6041")
            self.assertTrue(rep["ok"])
            self.assertEqual(rep["verdict"], "PASS")
            self.assertTrue(rep["stages"]["hv_win"])
            self.assertTrue(rep["stages"]["uefi_acpi"])
            self.assertTrue(rep["stages"]["uefi_smbios"])
            self.assertTrue(rep["stages"]["vgic_selftest_pass"])
            self.assertTrue(rep["stages"]["ramdisk_registered"])
            self.assertTrue(rep["stages"]["windows_loading_files"])
            self.assertEqual(rep["vgic_selftest"]["pass"], 53)
            self.assertTrue(rep["hv_win"]["sptm_emulation_seen"])
            self.assertEqual(rep["hv_win"]["vmid"], 1)

            # Write SHA-256 evidence bundle and verify it
            out_dir = root / "hw-probes"
            bundle = tether.write_evidence_bundle(log, rep, out_root=out_dir, label="t6041-pass")
            bdir = Path(bundle["bundle_dir"])
            self.assertTrue((bdir / "MANIFEST.json").is_file())

            verified = tether.verify_evidence_bundle(bdir)
            self.assertTrue(verified["ok"])
            self.assertEqual(verified["verdict"], "PASS")

            # Tamper with capture.log -> verify must detect SHA-256 mismatch!
            (bdir / "capture.log").write_text("TAMPERED\n", encoding="utf-8")
            tampered = tether.verify_evidence_bundle(bdir)
            self.assertFalse(tampered["ok"])
            self.assertTrue(any("SHA-256 mismatch" in p for p in tampered["problems"]))

    def test_verdict_pass_with_gaps(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            log = Path(td) / "gaps.log"
            log.write_text(MOCK_GAPS_LOG, encoding="utf-8")
            rep = tether.judge_uart_log(log, soc="t8112")
            self.assertTrue(rep["ok"])
            self.assertEqual(rep["verdict"], "PASS-WITH-GAPS")
            self.assertEqual(rep["vgic_selftest"]["gap"], 1)

    def test_verdict_fail_cases(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            # Self-test FAIL
            log1 = Path(td) / "fail1.log"
            log1.write_text(MOCK_FAIL_SELFTEST_LOG, encoding="utf-8")
            rep1 = tether.judge_uart_log(log1, soc="t6041")
            self.assertFalse(rep1["ok"])
            self.assertEqual(rep1["verdict"], "FAIL")

            # Bugcheck + RAM disk CRC mismatch
            log2 = Path(td) / "fail2.log"
            log2.write_text(MOCK_FAIL_PANIC_LOG, encoding="utf-8")
            rep2 = tether.judge_uart_log(log2, soc="t6041")
            self.assertFalse(rep2["ok"])
            self.assertEqual(rep2["verdict"], "FAIL")
            self.assertTrue(any("CRC-32" in f for f in rep2["failures"]))
            self.assertTrue(any("fault/crash" in f for f in rep2["failures"]))

            # Wrong SoC core count mismatch (passing T8112 8-core log against T6041 16-core expectation)
            log3 = Path(td) / "mismatch.log"
            log3.write_text(MOCK_GAPS_LOG, encoding="utf-8")
            rep3 = tether.judge_uart_log(log3, soc="t6041")
            self.assertFalse(rep3["ok"])
            self.assertEqual(rep3["verdict"], "FAIL")

    def test_verdict_incomplete_log(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            log = Path(td) / "incomplete.log"
            log.write_text(MOCK_INCOMPLETE_LOG, encoding="utf-8")
            rep = tether.judge_uart_log(log, soc="t6041")
            self.assertFalse(rep["ok"])
            self.assertEqual(rep["verdict"], "INCOMPLETE")

    def test_verdict_pass_t8132_mac16_13(self) -> None:
        mock_t8132_log = """\
HV WIN vGIC: 10 CPUs, 42-bit PA, GICD=0x5000000000, GICR=0x5100000000 (stride=0x20000)
HV WIN PSCI: chip 0x8132 -> 10 CPUs (6E + 4P) in 2 cluster(s), cpu_start_off=0x34000
HV WIN VMID: guest Stage-2 VMID=1 active (VTTBR_EL2=0x10040000000), SPTM_EMULATION enabled
[ASIWIN-ACPI] Installed MADT, PPTT, GTDT, FADT, DSDT (plus MCFG=60B, DBG2=92B) profile=t8132 cpus=10 clusters=2 L1/L2-PPTT=1024B psci=smc gicd=0x5000000000 gicr=0x5100000000
[ASIWIN-SMBIOS] Installed SMBIOS 3.0 (Types 0,1,2,3) product=Mac16,13 board=J715AP
vgic: summary: pass=53 fail=0 gap=0 skip=0 cores=10
[VGIC-SELFTEST] PASS (checks=53, gaps=0, cores=10, dist=0x5000000000, redist=0x5100000000)
"""
        with tempfile.TemporaryDirectory() as td:
            log = Path(td) / "t8132_pass.log"
            log.write_text(mock_t8132_log, encoding="utf-8")
            rep = tether.judge_uart_log(log, soc="t8132")
            self.assertTrue(rep["ok"])
            self.assertEqual(rep["verdict"], "PASS")
            self.assertEqual(rep["smbios"]["product"], "Mac16,13")
            self.assertEqual(rep["smbios"]["board"], "J715AP")
            self.assertEqual(rep["vgic_selftest"]["cores"], 10)
            self.assertTrue(rep["hv_win"]["sptm_emulation_seen"])


class TestM4LiveL2AndMac1613Parity(unittest.TestCase):
    def test_m4_live_l2_t8132_mac16_13_specs_mmio_and_dts(self) -> None:
        import live_m1n1_runner as runner
        import m2_l1_probe as l1_probe
        import m4_live_l2 as m4

        spec = m4.M4_SOC_SPECS["t8132"]
        self.assertEqual(spec["chip_id"], 0x8132)
        self.assertEqual(spec["machine_model"], "Mac16,13")
        self.assertEqual(spec["target_type"], "J715AP")
        self.assertEqual(spec["default_dram_gb"], 16)
        self.assertEqual(spec["display"], {"width": 2880, "height": 1864, "stride": 11520})
        self.assertEqual(len(spec["mpidrs"]), 10)
        # Live Mac16,13 verified CPU-physical ANS2 unified reg[9] MMIO (0x485CC0000 reg[3] faults L2C!)
        self.assertEqual(
            spec["ans_regs"],
            [
                (0x4C5CC0000, 0x60000),
                (0x481600000, 0x88000),
            ],
        )
        mmio = spec["mmio"]
        self.assertEqual(mmio["aic"], (0x381000000, 0x1CC000))
        self.assertEqual(mmio["uart0"], (0x3AD200000, 0x4000))
        self.assertEqual(mmio["pmgr"], (0x380700000, 0xCC000))
        self.assertEqual(mmio["sgx"], (0x300000000, 0x4000000))
        self.assertEqual(mmio["sgx_aux"], (0x300D00000, 0x180000))
        self.assertEqual(mmio["disp0"], (0x308000000, 0xC20000))
        self.assertEqual(mmio["dcp"], (0x30AE00000, 0x88000))
        self.assertEqual(mmio["usb_drd0"], (0x402280000, 0x11800))
        self.assertEqual(mmio["usb_drd1"], (0x40A280000, 0x11800))
        self.assertEqual(mmio["apcie"], (0x1CB0000000, 0x10000000))
        self.assertEqual(mmio["dart_apcie0"], (0x490000000, 0x20000))

        # ADT detection: chip_id and Mac16,13 / J715AP fallback
        self.assertEqual(m4.detect_m4_soc_from_adt({"/chosen": {"chip-id": 0x8132}}), "t8132")
        self.assertEqual(m4.detect_m4_soc_from_adt({"/chosen": {"chip-id": 0x6040}}), "t6040")
        self.assertEqual(m4.detect_m4_soc_from_adt({"/chosen": {"chip-id": 0x6041}}), "t6041")
        self.assertEqual(
            m4.detect_m4_soc_from_adt({"/": {"model": b"Mac16,13\x00", "target-type": b"J715AP\x00"}}),
            "t8132",
        )

        # Live Mac16,13 T8132 VRAM framebuffer contract in asiwin_tether.py
        self.assertEqual(
            tether.DEFAULT_SOC_SPECS["t8132"]["vram_framebuffer"],
            {"base": 0x103E0BB0000, "size": 0x1480000},
        )

        # Dynamic 42-bit RAM layout for 16 GB Mac16,13 (2880x1864 @ 0x103E0BB0000)
        layout = m4.compute_dynamic_ram_layout(
            phys_base=0x10000000000,
            mem_size=16 * 1024**3,
            heap_top=0x10009000000,
            fb_width=2880,
            fb_height=1864,
            fb_stride=11520,
            hw_fb_base=0x103E0BB0000,
            fb_depth=65566,
            ram_gb="max",
        )
        self.assertEqual(layout["fb_size"], 0x1480000)
        self.assertEqual(layout["guest_ram_base"], 0x10010000000)
        self.assertLessEqual(layout["guest_ram_base"] + layout["guest_ram_size"], layout["shadow_fb_base"])
        self.assertLessEqual(layout["fw_addr"] + 1024 * 1024, layout["ram_end"])

        # Rendered DTS & compiled DTB include live T8132 ANS regs, Mac16,13 geometry, and 10 CPUs
        dts = m4.render_guest_dts(
            soc="t8132",
            guest_ram_base=layout["guest_ram_base"],
            guest_ram_size=layout["guest_ram_size"],
            fb_base=layout["fb_base"],
            fb_w=2880,
            fb_h=1864,
            fb_stride=11520,
            enable_ans_uefi=True,
            enable_tpm=True,
        )
        self.assertIn("Mac16,13", dts)
        self.assertIn('"apple,j715", "apple,t8132"', dts)
        self.assertIn("width = <2880>;", dts)
        self.assertIn("height = <1864>;", dts)
        self.assertIn("stride = <11520>;", dts)
        self.assertIn("ans@4c5cc0000", dts)
        self.assertIn("<0x4 0xc5cc0000 0x0 0x60000>", dts)
        self.assertIn("<0x4 0x81600000 0x0 0x88000>", dts)
        self.assertNotIn("0x85cc0000", dts)
        self.assertEqual(dts.count('device_type = "cpu";'), 10)
        if m4.DTC.is_file():
            dtb = m4.build_guest_dtb(
                soc="t8132",
                guest_ram_base=layout["guest_ram_base"],
                guest_ram_size=layout["guest_ram_size"],
                fb_base=layout["fb_base"],
                fb_w=2880,
                fb_h=1864,
                fb_stride=11520,
                enable_ans_uefi=True,
            )
            self.assertEqual(dtb[:4], b"\xd0\x0d\xfe\xed")

        # L1 probe prefix & runner SoC recognition across Mac14,2 / Mac16,13 / Mac16,7 / Mac16,5
        self.assertEqual(l1_probe.derive_probe_prefix("Mac16,13", 0x8132), "mac16_13")
        self.assertEqual(l1_probe.derive_probe_prefix("Mac14,2", 0x8112), "mac14_2")
        self.assertEqual(l1_probe.derive_probe_prefix("Mac16,5", 0x6041), "mac16_5")
        self.assertEqual(l1_probe.derive_probe_prefix(None, 0x8132), "t8132")
        self.assertEqual(runner.identify_soc_profile(chip_id=0x8132, model="Mac16,13"), "t8132")
        self.assertEqual(runner.identify_soc_profile(model="Mac16,13", compatible=["J715AP"]), "t8132")
        self.assertEqual(runner.identify_soc_profile(chip_id=0x6040, model="Mac16,7"), "t6040")
        self.assertEqual(runner.identify_soc_profile(chip_id=0x6041, model="Mac16,5"), "t6041")
        self.assertEqual(runner.identify_soc_profile(chip_id=0x8112, model="Mac14,2"), "t8112")

    def test_m4_live_l2_render_dts_geometry_reuse_winram_and_deadline_wrapper(self) -> None:
        import io
        import time
        from unittest import mock

        import m4_live_l2 as m4

        # Verify cmd_render_dts uses exact per-SoC display geometry & FB bases
        for soc, exp_fb, exp_w, exp_h in (
            ("t8132", "framebuffer@103e0bb0000", 2880, 1864),
            ("t6040", "framebuffer@105fe000000", 3024, 1964),
            ("t6041", "framebuffer@10bd1474000", 3456, 2234),
        ):
            buf = io.StringIO()
            with mock.patch("sys.stdout", buf):
                rc = m4.main(["render-dts", "--soc", soc])
            self.assertEqual(rc, 0)
            dts = buf.getvalue()
            self.assertIn(exp_fb, dts)
            self.assertIn(f"width = <{exp_w}>;", dts)
            self.assertIn(f"height = <{exp_h}>;", dts)
            self.assertIn(f"stride = <{exp_w * 4}>;", dts)

        # Verify --reuse-winram flag and ASIWIN_M1N1_DEV auto-discovery
        with mock.patch.dict(os.environ, {"ASIWIN_M1N1_DEV": "/dev/cu.usbmodemTESTM41"}, clear=False):
            ap = m4.build_arg_parser()
            args = ap.parse_args(["boot-uefi", "--reuse-winram"])
            self.assertEqual(args.dev, "/dev/cu.usbmodemTESTM41")
            self.assertTrue(args.reuse_winram)

        # Verify _DeadlineSerialWrapper enforces real wall-clock timeout even on chatty serial output
        class ChattyDev:
            timeout = 1.0

            def read(self, _size: int = 1) -> bytes:
                time.sleep(0.02)
                return b"X"

            def write(self, data: bytes) -> int:
                return len(data)

            def flush(self) -> None:
                pass

            def close(self) -> None:
                pass

        wrapper = m4._DeadlineSerialWrapper(ChattyDev(), time.monotonic() + 0.08, 0.08)
        with self.assertRaises(TimeoutError):
            for _ in range(50):
                wrapper.read(1)

        # Verify cmd_exit_guest & cmd_cold_reboot use minimal UartInterface + M1N1Proxy (NO ProxyUtils) and close FD
        from enum import IntEnum

        class FakeSTART(IntEnum):
            BOOT = 0
            EXCEPTION = 1
            EXCEPTION_LOWER = 2
            HV = 3

        class FakeEXC(IntEnum):
            SYNC = 0
            IRQ = 1
            FIQ = 2
            SERROR = 3

        created_devs: list[object] = []

        class MockSerialDev:
            def __init__(self) -> None:
                self.timeout = 3.0
                self.in_waiting = 0
                self.closed = False
                created_devs.append(self)

            def reset_input_buffer(self) -> None:
                pass

            def read(self, _n: int) -> bytes:
                return b""

            def close(self) -> None:
                self.closed = True

        class MockIface:
            def __init__(self, device: str, debug: bool = False) -> None:
                self.device = device
                self.dev = MockSerialDev()
                self.nop_calls = 0

            def set_handler(self, *_args: object) -> None:
                pass

            def nop(self) -> None:
                self.nop_calls += 1

        class MockProxy:
            def __init__(self, _iface: object, debug: bool = False) -> None:
                self.exit_codes: list[int] = []
                self.rebooted = False

            def exit(self, code: int) -> None:
                self.exit_codes.append(code)

            def reboot(self) -> None:
                self.rebooted = True

        def forbidden_proxyutils(*_a: object, **_kw: object) -> object:
            raise AssertionError("ProxyUtils must NOT be called during exit-guest or cold-reboot!")

        fake_m = {
            "START": FakeSTART,
            "EXC": FakeEXC,
            "UartInterface": MockIface,
            "M1N1Proxy": MockProxy,
            "ProxyUtils": forbidden_proxyutils,
        }
        with (
            mock.patch.object(m4, "_import_m1n1", return_value=fake_m),
            mock.patch.object(m4.time, "sleep", lambda _s: None),
        ):
            rc_exit = m4.main(["--dev", "/dev/cu.usbmodemTESTM41", "exit-guest"])
            self.assertEqual(rc_exit, 0)
            self.assertTrue(all(d.closed for d in created_devs))  # type: ignore[attr-defined]

            # Simulate disconnect (False) then re-enumeration (True) during cold-reboot
            exists_seq = iter([False, False, True, True, True])
            fake_chr_stat = types.SimpleNamespace(st_mode=0o020660)  # S_IFCHR
            with (
                mock.patch.object(m4.os.path, "exists", side_effect=lambda _p: next(exists_seq, True)),
                mock.patch.object(m4.os, "stat", return_value=fake_chr_stat),
            ):
                rc_reb = m4.main(["--dev", "/dev/cu.usbmodemTESTM41", "cold-reboot", "--wait-timeout", "5"])
            self.assertEqual(rc_reb, 0)
            self.assertTrue(all(d.closed for d in created_devs))  # type: ignore[attr-defined]

    def test_m4_debug_loop_port_discovery_flags_fatal_stop_and_retry(self) -> None:
        from unittest import mock

        import m4_debug_loop as dbg

        # 1. Runtime safety guards
        dbg._assert_no_m1n1_setup()
        self.assertEqual(dbg.assert_safe_tty("/dev/cu.usbmodemM4A001"), "/dev/cu.usbmodemM4A001")
        for bad in ("/dev/disk0", "/dev/null", "/dev/cu.usbmodem", "/dev/cu.debug-console"):
            with self.assertRaises(ValueError):
                dbg.assert_safe_tty(bad)

        # 2. *1 / *3 same-prefix port discovery + ASIWIN_M1N1_DEV / ASIWIN_VLINK_DEV overrides
        ports = [
            "/dev/cu.usbmodemM2A001",
            "/dev/cu.usbmodemM2A002",
            "/dev/cu.usbmodemM4B001",
            "/dev/cu.usbmodemM4B002",
            "/dev/cu.usbmodemM4B003",
        ]
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("ASIWIN_M1N1_DEV", None)
            os.environ.pop("ASIWIN_VLINK_DEV", None)
            # Prefers paired *1 + same-prefix *3
            self.assertEqual(
                dbg.discover_usbmodem_ports(ports),
                ("/dev/cu.usbmodemM4B001", "/dev/cu.usbmodemM4B003"),
            )
            # Explicit proxy M2A001 must NOT pair with M4B003 from a different prefix
            self.assertEqual(
                dbg.discover_usbmodem_ports(ports, explicit_proxy="/dev/cu.usbmodemM2A001"),
                ("/dev/cu.usbmodemM2A001", None),
            )
            # No *1 port at all -> proxy is None
            self.assertEqual(
                dbg.discover_usbmodem_ports(["/dev/cu.usbmodemM4B002", "/dev/cu.usbmodemM4B003"]),
                (None, None),
            )

        with mock.patch.dict(
            os.environ,
            {
                "ASIWIN_M1N1_DEV": "/dev/cu.usbmodemENV001",
                "ASIWIN_VLINK_DEV": "/dev/cu.usbmodemENV003",
            },
            clear=False,
        ):
            self.assertEqual(
                dbg.discover_usbmodem_ports(ports),
                ("/dev/cu.usbmodemENV001", "/dev/cu.usbmodemENV003"),
            )

        # 3. Default --efi=None, default --flags=0x04, --enable-vlink adds 0x20080
        ap = dbg.build_parser()
        args_default = ap.parse_args([])
        self.assertIsNone(args_default.efi)
        self.assertEqual(args_default.flags, 0x04)
        self.assertFalse(args_default.enable_vlink)
        cmd_default = dbg.build_boot_cmd(args_default, "/dev/cu.usbmodemM4B001")
        self.assertNotIn("--efi", cmd_default)
        self.assertIn("0x4", cmd_default)

        args_vlink = ap.parse_args(["--enable-vlink"])
        self.assertEqual(dbg.resolve_boot_flags(args_vlink.flags, args_vlink.enable_vlink), 0x20084)
        cmd_vlink = dbg.build_boot_cmd(args_vlink, "/dev/cu.usbmodemM4B001")
        self.assertIn("0x20084", cmd_vlink)

        # 4. Immediate early stop on FATAL_PATTERNS (child script sleeps 30s after printing fatal line)
        with tempfile.TemporaryDirectory() as td:
            tdir = Path(td)
            boot_log = tdir / "boot.log"
            fake_boot = [
                sys.executable,
                "-u",
                "-c",
                (
                    "import time; print('[M4-L2b] Starting EL1 guest @ 0x10010200000', flush=True); "
                    "print('HV: Guest SError (ESR=0xbf000002)', flush=True); "
                    "time.sleep(30)"
                ),
            ]
            t0 = __import__("time").monotonic()
            mon = dbg.monitor_boot_session(
                fake_boot,
                boot_log,
                dev="/dev/cu.usbmodemM4B001",
                vlink_dev=None,
                run_dir=tdir,
                run_seconds=30.0,
                silence_timeout=20.0,
                probe_interval=0.0,
                profile="mac16_13",
                hw30=True,
                native=False,
                all_cpus=True,
                poll_vlink=False,
            )
            elapsed = __import__("time").monotonic() - t0
            self.assertEqual(mon["stop_reason"], "fatal_pattern")
            self.assertEqual(len(mon["fatal_hits"]), 1)
            self.assertIn("Guest SError", mon["fatal_hits"][0])
            self.assertLess(elapsed, 6.0, "monitor_boot_session should stop child immediately on FATAL_PATTERNS")

            # 4b. TTY silence watchdog stops hung guest child promptly
            silent_boot = [
                sys.executable,
                "-u",
                "-c",
                "import time; print('[M4-L2b] Starting EL1 guest @ 0x10010200000', flush=True); time.sleep(30)",
            ]
            t1 = __import__("time").monotonic()
            mon_sil = dbg.monitor_boot_session(
                silent_boot,
                tdir / "silent.log",
                dev="/dev/cu.usbmodemM4B001",
                vlink_dev=None,
                run_dir=tdir,
                run_seconds=30.0,
                silence_timeout=0.6,
                probe_interval=0.0,
                profile="mac16_13",
                hw30=True,
                native=False,
                all_cpus=True,
                poll_vlink=False,
            )
            self.assertEqual(mon_sil["stop_reason"], "tty_silence_timeout")
            self.assertLess(__import__("time").monotonic() - t1, 5.0)

            # 5. --max-retries automatic recovery + retry loop with break_in_errors recorded in summary.json
            attempt_calls: list[int] = []

            def fake_single_attempt(a, dev, vuart, att_dir, *, is_final_allowed_attempt):
                idx = len(attempt_calls) + 1
                attempt_calls.append(idx)
                att_dir.mkdir(parents=True, exist_ok=True)
                if idx == 1:
                    return {
                        "proxy_dev": dev,
                        "vuart_dev": vuart,
                        "vlink_dev": vuart,
                        "run_dir": str(att_dir),
                        "boot_log": str(att_dir / "boot.log"),
                        "boot_rc": 0,
                        "stop_reason": "fatal_pattern",
                        "fatal_hits": ["HV: Guest SError"],
                        "vlink_ready": False,
                        "vlink_ping": None,
                        "vlink_ready_elapsed_s": None,
                        "peeks": [],
                        "proxy_ready": False,
                        "break_in_errors": ["attempt 1: UartTimeout: timeout"],
                        "result": {"proxy_ready": False, "recovery": "none"},
                    }
                return {
                    "proxy_dev": dev,
                    "vuart_dev": vuart,
                    "vlink_dev": vuart,
                    "run_dir": str(att_dir),
                    "boot_log": str(att_dir / "boot.log"),
                    "boot_rc": 0,
                    "stop_reason": "completed",
                    "fatal_hits": [],
                    "vlink_ready": True,
                    "vlink_ping": {"hostname": "M4WIN"},
                    "vlink_ready_elapsed_s": 5.2,
                    "peeks": [],
                    "proxy_ready": True,
                    "break_in_errors": [],
                    "result": {"proxy_ready": True, "triage": {"ki_bugcheck_data": {"active": False}}},
                }

            recover_calls: list[tuple[str, str]] = []
            with (
                mock.patch.object(dbg, "RUNS_ROOT", tdir / "runs"),
                mock.patch.object(
                    dbg,
                    "wait_for_proxy_port",
                    return_value=("/dev/cu.usbmodemM4B001", "/dev/cu.usbmodemM4B003"),
                ),
                mock.patch.object(dbg, "run_single_attempt", side_effect=fake_single_attempt),
                mock.patch.object(
                    dbg,
                    "recover_to_proxy",
                    side_effect=lambda dev, mode, **_kw: (recover_calls.append((dev, mode)), "exit-guest")[1],
                ),
            ):
                rc = dbg.main(["--max-retries", "2", "--label", "unit"])
            self.assertEqual(rc, 0)
            self.assertEqual(len(attempt_calls), 2)
            self.assertEqual(len(recover_calls), 1)
            summaries = list((tdir / "runs").glob("m4-debug-unit-*/summary.json"))
            self.assertEqual(len(summaries), 1)
            doc = json.loads(summaries[0].read_text(encoding="utf-8"))
            self.assertEqual(doc["total_attempts"], 2)
            self.assertEqual(doc["attempts"][0]["break_in_errors"], ["attempt 1: UartTimeout: timeout"])
            self.assertTrue(doc["vlink_ready"])

    def test_m4_no_smp_and_tether_wdt_flags_forwarding_and_watchdog_fatal_patterns(self) -> None:
        import m4_debug_loop as dbg
        import m4_live_l2 as m4

        # 1. Verify exact HV_WIN_FLAG bitmasks
        self.assertEqual(m4.HV_WIN_FLAG_NO_SMP, 1 << 26)
        self.assertEqual(m4.HV_WIN_FLAG_NO_SMP, 0x04000000)
        self.assertEqual(m4.HV_WIN_FLAG_TETHER_WDT, 1 << 27)
        self.assertEqual(m4.HV_WIN_FLAG_TETHER_WDT, 0x08000000)

        # 2. Verify m4_live_l2.py CLI parsing & resolve_hv_win_flags()
        ap_l2 = m4.build_arg_parser()
        args_base = ap_l2.parse_args(["boot-uefi", "--flags", "0x4"])
        self.assertFalse(args_base.no_smp)
        self.assertFalse(args_base.tether_wdt)
        self.assertEqual(m4.resolve_hv_win_flags(args_base), 0x4)

        args_no_smp = ap_l2.parse_args(["boot-uefi", "--flags", "0x4", "--no-smp"])
        self.assertTrue(args_no_smp.no_smp)
        self.assertEqual(m4.resolve_hv_win_flags(args_no_smp), 0x4 | m4.HV_WIN_FLAG_NO_SMP)

        args_wdt = ap_l2.parse_args(["boot-uefi", "--flags", "0x4", "--tether-wdt"])
        self.assertTrue(args_wdt.tether_wdt)
        self.assertEqual(m4.resolve_hv_win_flags(args_wdt), 0x4 | m4.HV_WIN_FLAG_TETHER_WDT)

        args_both = ap_l2.parse_args(
            ["boot-uefi", "--flags", "0x4", "--enable-tpm", "--no-smp", "--tether-wdt"]
        )
        self.assertEqual(
            m4.resolve_hv_win_flags(args_both),
            0x4 | m4.HV_WIN_FLAG_VTPM | m4.HV_WIN_FLAG_NO_SMP | m4.HV_WIN_FLAG_TETHER_WDT,
        )

        # 3. Verify m4_debug_loop.py defaults (--tether-wdt ON, --no-smp OFF) and forwarding
        ap_dbg = dbg.build_parser()
        dbg_default = ap_dbg.parse_args([])
        self.assertFalse(dbg_default.no_smp)
        self.assertTrue(dbg_default.tether_wdt)
        cmd_default = dbg.build_boot_cmd(dbg_default, "/dev/cu.usbmodemM4B001")
        self.assertIn("--tether-wdt", cmd_default)
        self.assertNotIn("--no-smp", cmd_default)

        dbg_no_wdt = ap_dbg.parse_args(["--no-tether-wdt"])
        self.assertFalse(dbg_no_wdt.tether_wdt)
        cmd_no_wdt = dbg.build_boot_cmd(dbg_no_wdt, "/dev/cu.usbmodemM4B001")
        self.assertNotIn("--tether-wdt", cmd_no_wdt)

        dbg_re_wdt = ap_dbg.parse_args(["--no-tether-wdt", "--tether-wdt", "--no-smp"])
        self.assertTrue(dbg_re_wdt.tether_wdt)
        self.assertTrue(dbg_re_wdt.no_smp)
        cmd_re_wdt = dbg.build_boot_cmd(dbg_re_wdt, "/dev/cu.usbmodemM4B001")
        self.assertIn("--tether-wdt", cmd_re_wdt)
        self.assertIn("--no-smp", cmd_re_wdt)

        # 4. Verify watchdog bark & storm/unhandled-sync breaker lines match FATAL_PATTERNS
        for line in (
            "HV watchdog: bark!",
            "[CPU9] HV watchdog: bark! guest hung for 10s, opening uartproxy",
            "HV WIN FIQ STORM: breaking to uartproxy",
            "HV WIN IRQ STORM: breaking to uartproxy",
            "HV WIN UNHANDLED SYNC: ESR=0x96000004",
        ):
            self.assertTrue(
                any(pat.search(line) for pat in dbg.FATAL_PATTERNS),
                f"Expected FATAL_PATTERNS to match: {line!r}",
            )

        # 5. Verify monitor_boot_session immediately stops on 'HV watchdog: bark!'
        with tempfile.TemporaryDirectory() as td:
            tdir = Path(td)
            bark_boot = [
                sys.executable,
                "-u",
                "-c",
                (
                    "import time; print('[M4-L2b] Starting EL1 guest @ 0x10010200000', flush=True); "
                    "print('HV watchdog: bark! CPU 9 opening uartproxy', flush=True); "
                    "time.sleep(30)"
                ),
            ]
            t0 = __import__("time").monotonic()
            mon = dbg.monitor_boot_session(
                bark_boot,
                tdir / "bark.log",
                dev="/dev/cu.usbmodemM4B001",
                vlink_dev=None,
                run_dir=tdir,
                run_seconds=30.0,
                silence_timeout=20.0,
                probe_interval=0.0,
                profile="mac16_13",
                hw30=True,
                native=False,
                all_cpus=True,
                poll_vlink=False,
            )
            self.assertEqual(mon["stop_reason"], "fatal_pattern")
            self.assertEqual(len(mon["fatal_hits"]), 1)
            self.assertIn("HV watchdog: bark!", mon["fatal_hits"][0])
            self.assertLess(__import__("time").monotonic() - t0, 6.0)


class TestM2SerialNumberAndTtyGuards(unittest.TestCase):
    def test_extract_adt_serial_number_variants_and_fallbacks(self) -> None:
        import m2_live_l2 as l2

        # 1. m1n1-like ADT object with root._properties["serial-number"] (NUL-terminated bytes)
        class FakeRoot:
            def __init__(self, props: dict[str, object]) -> None:
                self._properties = props

        class FakeAdt:
            def __init__(self, root: object) -> None:
                self._root = root

            def __getitem__(self, key: str) -> object:
                if key == "/":
                    return self._root
                raise KeyError(key)

        adt_bytes = FakeAdt(FakeRoot({"serial-number": b"C02EXAMPLE\x00\x00"}))
        self.assertEqual(l2.extract_adt_serial_number(adt_bytes), "C02EXAMPLE")

        # 2. Attribute access style (adt["/"].serial_number)
        class AttrRoot:
            serial_number = "  C02M2AIR1234\x00garbage  "

        self.assertEqual(l2.extract_adt_serial_number(FakeAdt(AttrRoot())), "C02M2AIR1234")

        # 3. Dict-style ADT with control chars and quotes (sanitized safely)
        self.assertEqual(
            l2.extract_adt_serial_number({"/": {"serial-number": "AB\x07\x1bCD\"\\EF\n"}}),
            'ABCD"\\EF',
        )

        # 4. Graceful fallbacks (missing, None, empty, non-ASCII only, raising ADT) -> None, never crashes
        self.assertIsNone(l2.extract_adt_serial_number(None))
        self.assertIsNone(l2.extract_adt_serial_number({}))
        self.assertIsNone(l2.extract_adt_serial_number({"/": {"serial-number": b"\x00\x00\x01\x02"}}))
        self.assertIsNone(l2.extract_adt_serial_number({"/": {"serial-number": "\x80\xff"}}))

        class BrokenAdt:
            def __getitem__(self, _key: str) -> object:
                raise RuntimeError("boom")

        self.assertIsNone(l2.extract_adt_serial_number(BrokenAdt()))

    def test_render_guest_dts_and_dtb_serial_injection(self) -> None:
        import m2_live_l2 as l2

        dts = l2.render_guest_dts(
            guest_ram_base=0x880000000,
            guest_ram_size=4 * 1024 * 1024 * 1024,
            fb_base=0xBD0000000,
            fb_w=2560,
            fb_h=1664,
            fb_stride=10240,
            serial_number='C02EX"A\\MPLE\x00ignored',
        )
        self.assertIn('serial-number = "C02EX\\"A\\\\MPLE";', dts)

        # Omitted cleanly when serial_number is None or invalid
        dts_none = l2.render_guest_dts(
            guest_ram_base=0x880000000,
            guest_ram_size=4 * 1024 * 1024 * 1024,
            fb_base=0xBD0000000,
            fb_w=2560,
            fb_h=1664,
            fb_stride=10240,
            serial_number=None,
        )
        self.assertNotIn("serial-number", dts_none)

        # If dtc is installed on host, verify compiled DTB embeds the exact serial-number string
        if l2.DTC.is_file():
            dtb = l2.build_guest_dtb(
                guest_ram_base=0x880000000,
                guest_ram_size=4 * 1024 * 1024 * 1024,
                fb_base=0xBD0000000,
                fb_w=2560,
                fb_h=1664,
                fb_stride=10240,
                serial_number="C02EXAMPLE",
            )
            self.assertEqual(dtb[:4], b"\xd0\x0d\xfe\xed")
            self.assertIn(b"serial-number\x00", dtb)
            self.assertIn(b"C02EXAMPLE\x00", dtb)

    def test_probe_and_inspect_safe_tty_and_lazy_import(self) -> None:
        import m2_l1_probe as probe
        import m2_live_l2 as l2
        import m2_win_inspect as inspect

        for mod in (probe, inspect, l2):
            self.assertEqual(
                mod.assert_safe_tty("/dev/cu.usbmodemASIWIN0001"),
                "/dev/cu.usbmodemASIWIN0001",
            )
            for bad in (
                "/dev/disk0",
                "/dev/rdisk1",
                "/dev/null",
                "/dev/cu.debug-console",
                "/dev/cu.Bluetooth-Incoming-Port",
                "/dev/cu.usbmodem",
                "/dev/cu.usbmodem/../disk0",
                "/tmp/fake_tty",
            ):
                with self.assertRaises(ValueError, msg=f"{mod.__name__} should refuse {bad}"):
                    mod.assert_safe_tty(bad)


class TestM2ExtractAndStage(unittest.TestCase):
    def test_refuses_unsafe_output_dirs(self) -> None:
        import m2_extract_and_stage as stage

        repo_source = Path(__file__).resolve().parent.parent / "source"
        unsafe_targets = [
            Path("/"),
            Path("/System"),
            Path("/System/Library/Firmware"),
            Path("/Preboot"),
            Path("/Preboot/test"),
            Path("/System/Volumes/Preboot/foo"),
            Path("/Volumes/w11-dev/images/test"),
            Path("source"),
            Path("source/nested"),
            repo_source,
            repo_source / "nested",
            Path.home(),
        ]
        for bad in unsafe_targets:
            with self.assertRaises(stage.UnsafeOutputError, msg=f"Should refuse {bad}"):
                stage.assert_safe_output_dir(bad)

        # Refuse symlink output directory
        with tempfile.TemporaryDirectory() as td:
            real_dir = Path(td) / "real"
            real_dir.mkdir()
            link_dir = Path(td) / "link"
            link_dir.symlink_to(real_dir)
            with self.assertRaises(stage.UnsafeOutputError):
                stage.assert_safe_output_dir(link_dir)

    def test_dry_run_writes_nothing_and_real_stage_layout(self) -> None:
        import m2_extract_and_stage as stage

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            fake_wifi = root / "wifi" / "C-4387__s-C2"
            fake_bt = root / "bluetooth"
            fake_isp = root / "preboot" / "UUID" / "restore" / "Firmware" / "isp_bni"
            fake_wifi.mkdir(parents=True)
            fake_bt.mkdir(parents=True)
            fake_isp.mkdir(parents=True)

            (fake_wifi / "maldives.trx").write_bytes(b"HDR0_FAKE_TRX_PAYLOAD")
            (fake_wifi / "P-maldives_M-TPHN.txt").write_bytes(b"manfid=0x2d0\n")
            (fake_wifi / "maldives.clmb").write_bytes(b"CLMB_DATA")
            (fake_wifi / "maldives.txcb").write_bytes(b"TXCB_DATA")
            (fake_bt / "BCM4387C2_MaldivesES2.hcd").write_bytes(b"HCD_BT_FW")
            (fake_isp / "adc-j413.im4p").write_bytes(b"IM4P_ISP_FW")
            (fake_isp / "isp-setfile-j413.setfile").write_bytes(b"SETFILE_J413")

            dry_out = root / "dry_stage"
            rc = stage.main(
                [
                    "--dry-run",
                    "--out",
                    str(dry_out),
                    "--search-root",
                    str(root / "wifi"),
                    "--search-root",
                    str(fake_bt),
                    "--search-root",
                    str(root / "preboot"),
                    "--codename",
                    "maldives",
                ]
            )
            self.assertEqual(rc, 0)
            self.assertFalse(dry_out.exists(), "--dry-run must NOT create output directory")

            # Now test real staging into temp dir
            real_out = root / "real_stage"
            manifest = stage.collect_and_stage(
                real_out,
                dry_run=False,
                search_roots=[root / "wifi", fake_bt, root / "preboot"],
                codename="maldives",
            )
            self.assertTrue((real_out / "brcm" / "brcmfmac4387c2-pcie.trx").is_file())
            self.assertTrue((real_out / "brcm" / "brcmfmac4387c2-pcie.bin").is_file())
            self.assertTrue((real_out / "brcm" / "brcmfmac4387c2-pcie.txt").is_file())
            self.assertTrue((real_out / "brcm" / "brcmfmac4387c2-pcie.clmb").is_file())
            self.assertTrue((real_out / "brcm" / "brcmfmac4387c2-pcie.txcb").is_file())
            self.assertTrue((real_out / "brcm" / "brcmbt4387c2-pcie.hcd").is_file())
            self.assertTrue((real_out / "AppleFirmware" / "brcmfmac4387c2-pcie.trx").is_file())
            self.assertTrue((real_out / "AppleFirmware" / "isp" / "isp-fw.bin").is_file())
            self.assertTrue((real_out / "AppleFirmware" / "isp" / "isp-setfile-j413.bin").is_file())
            self.assertTrue((real_out / "manifest.json").is_file())
            self.assertTrue((real_out / "Install-M2Firmware.ps1").is_file())
            self.assertGreaterEqual(manifest["staged_count"], 10)

            # CLI refuses unsafe dir with exit code 2
            rc_bad = stage.main(["--dry-run", "--out", "/Preboot/bad"])
            self.assertEqual(rc_bad, 2)


class TestPrepareL4MediaRegfAndPs1(unittest.TestCase):
    @staticmethod
    def _load_prepare_l4() -> types.ModuleType:
        tools_dir = str(Path(__file__).resolve().parent.parent / "tools")
        if tools_dir not in sys.path:
            sys.path.insert(0, tools_dir)
        import prepare_l4_media  # type: ignore

        return prepare_l4_media

    @staticmethod
    def _make_regf_header(root_cell: int, hbin_size: int = 0x1000) -> bytearray:
        buf = bytearray(0x1000 + hbin_size)
        buf[0:4] = b"regf"
        struct.pack_into("<I", buf, 0x24, root_cell)
        buf[0x1000:0x1004] = b"hbin"
        return buf

    @staticmethod
    def _write_nk(
        buf: bytearray,
        cell_off: int,
        name: bytes,
        *,
        n_sub: int = 0,
        sub_off: int = 0xFFFFFFFF,
        n_val: int = 0,
        val_off: int = 0xFFFFFFFF,
        name_len_override: int | None = None,
    ) -> None:
        off = 0x1000 + cell_off
        struct.pack_into("<i", buf, off, -(80 + len(name)))
        buf[off + 4 : off + 6] = b"nk"
        struct.pack_into("<H", buf, off + 6, 0x20)  # ASCII name flag
        struct.pack_into("<I", buf, off + 24, n_sub)
        struct.pack_into("<I", buf, off + 32, sub_off)
        struct.pack_into("<I", buf, off + 40, n_val)
        struct.pack_into("<I", buf, off + 44, val_off)
        struct.pack_into("<H", buf, off + 76, len(name) if name_len_override is None else name_len_override)
        buf[off + 80 : off + 80 + len(name)] = name

    def test_parse_regf_hive_malformed_and_cyclic_safety(self) -> None:
        mod = self._load_prepare_l4()

        # 1. Cyclic nk -> li -> nk (self-cycle) must terminate cleanly
        buf_nk_cycle = self._make_regf_header(root_cell=0x20)
        self._write_nk(buf_nk_cycle, 0x20, b"Root", n_sub=1, sub_off=0x100)
        lo = 0x1000 + 0x100
        buf_nk_cycle[lo + 4 : lo + 6] = b"li"
        struct.pack_into("<H", buf_nk_cycle, lo + 6, 1)
        struct.pack_into("<I", buf_nk_cycle, lo + 8, 0x20)  # points back to Root!
        tree_cycle = mod.parse_regf_hive(bytes(buf_nk_cycle))
        self.assertIn("Root", tree_cycle)

        # 2. Cyclic ri -> ri self-referencing index list must terminate cleanly
        buf_ri_cycle = self._make_regf_header(root_cell=0x20)
        self._write_nk(buf_ri_cycle, 0x20, b"Root", n_sub=1, sub_off=0x100)
        lo = 0x1000 + 0x100
        buf_ri_cycle[lo + 4 : lo + 6] = b"ri"
        struct.pack_into("<H", buf_ri_cycle, lo + 6, 2)
        struct.pack_into("<I", buf_ri_cycle, lo + 8, 0x100)
        struct.pack_into("<I", buf_ri_cycle, lo + 12, 0x100)
        tree_ri = mod.parse_regf_hive(bytes(buf_ri_cycle))
        self.assertIn("Root", tree_ri)

        # 3. Huge lcnt=0xFFFF on truncated lf/lh/li/ri must NEVER OOB-read / raise struct.error
        for sig in (b"lf", b"lh", b"li", b"ri"):
            buf_oob = self._make_regf_header(root_cell=0x20, hbin_size=0x200)
            self._write_nk(buf_oob, 0x20, b"Root", n_sub=100, sub_off=0x1F0)
            lo = 0x1000 + 0x1F0
            buf_oob[lo + 4 : lo + 6] = sig
            struct.pack_into("<H", buf_oob, lo + 6, 0xFFFF)
            tree_oob = mod.parse_regf_hive(bytes(buf_oob))
            self.assertIn("Root", tree_oob)

        # 4. Huge n_val=0xFFFFFFFF and OOB vk data offset must never hang or OOB-read
        buf_val = self._make_regf_header(root_cell=0x20, hbin_size=0x200)
        self._write_nk(buf_val, 0x20, b"Root", n_val=0xFFFFFFFF, val_off=0x100)
        vlist_off = 0x1000 + 0x100
        struct.pack_into("<I", buf_val, vlist_off + 4, 0x140)
        vo = 0x1000 + 0x140
        buf_val[vo + 4 : vo + 6] = b"vk"
        struct.pack_into("<H", buf_val, vo + 6, 4)  # vn_len
        struct.pack_into("<I", buf_val, vo + 8, 0x100000)  # huge OOB data len
        struct.pack_into("<I", buf_val, vo + 12, 0x180)  # d_off
        struct.pack_into("<I", buf_val, vo + 16, 3)  # REG_BINARY
        struct.pack_into("<H", buf_val, vo + 20, 1)  # ASCII flag
        buf_val[vo + 24 : vo + 28] = b"Test"
        tree_val = mod.parse_regf_hive(bytes(buf_val))
        self.assertEqual(tree_val["Root"]["Test"], (3, b""))

        # 5. Truncated nk name_len past end of buffer must not crash
        buf_trunc = self._make_regf_header(root_cell=0x20, hbin_size=0x100)
        self._write_nk(buf_trunc, 0x20, b"Hi", name_len_override=0x4000)
        self.assertEqual(mod.parse_regf_hive(bytes(buf_trunc)), {})

    def test_stage_l4_ps1_template_has_ps51_root_and_hive_unload_fixes(self) -> None:
        mod = self._load_prepare_l4()
        ps1 = mod.STAGE_L4_PS1_TEMPLATE
        self.assertIn("function Normalize-RootPath", ps1)
        self.assertIn("$TargetRoot = Normalize-RootPath $TargetRoot", ps1)
        self.assertIn("$created.Dispose()", ps1)
        self.assertIn("for ($attempt = 1; $attempt -le 6; $attempt++)", ps1)


if __name__ == "__main__":
    unittest.main()
