#!/usr/bin/env python3
"""Unit tests for bringup/m2_agx_probe.py (Gate-0 Read-Only M2 AGX Probe)."""
from __future__ import annotations

import ast
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

BRINGUP_DIR = Path(__file__).resolve().parent
if str(BRINGUP_DIR) not in sys.path:
    sys.path.insert(0, str(BRINGUP_DIR))

import m2_agx_probe as probe  # noqa: E402

PROBE_SRC_PATH = BRINGUP_DIR / "m2_agx_probe.py"
LIVE_ADT_CACHE_PATH = Path("/Volumes/w11-dev/cache/mac14_2_adt_live.bin")


class TestCheck12SafetyAndReadOnly(unittest.TestCase):
    """Verify Check-12 zero-PMU-write and read-only safety invariants."""

    def test_ast_zero_banned_imports(self) -> None:
        src = PROBE_SRC_PATH.read_text(encoding="utf-8")
        tree = ast.parse(src, filename=str(PROBE_SRC_PATH))
        banned = {"m1n1.setup", "m1n1.hw.pmu"}
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    self.assertNotIn(alias.name, banned)
                    for b in banned:
                        self.assertFalse(alias.name.startswith(b + "."), f"Banned import: {alias.name}")
            elif isinstance(node, ast.ImportFrom):
                mod = node.module or ""
                self.assertNotIn(mod, banned)
                for b in banned:
                    self.assertFalse(mod.startswith(b + "."), f"Banned from-import: {mod}")
        # Must include Check-12 runtime sys.modules guard referencing m1n1.setup
        self.assertIn("m1n1.setup", src)
        self.assertIn("sys.modules", src)

    def test_ast_zero_mmio_or_pmu_write_calls(self) -> None:
        src = PROBE_SRC_PATH.read_text(encoding="utf-8")
        tree = ast.parse(src, filename=str(PROBE_SRC_PATH))
        forbidden_calls = {
            "write8",
            "write16",
            "write32",
            "write64",
            "writemem",
            "mask32",
            "set32",
            "clear32",
            "poke_sgx",
            "pmgr_power_enable",
            "pmgr_set_mode",
        }
        for node in ast.walk(tree):
            if isinstance(node, ast.Call):
                fn = node.func
                if isinstance(fn, ast.Attribute):
                    self.assertNotIn(fn.attr, forbidden_calls, f"Forbidden write call: .{fn.attr}()")
                elif isinstance(fn, ast.Name):
                    self.assertNotIn(fn.id, forbidden_calls, f"Forbidden write call: {fn.id}()")

    def test_runtime_guard_trips_if_banned_module_loaded(self) -> None:
        with mock.patch.dict(sys.modules, {"m1n1.setup": object()}):
            with self.assertRaises(AssertionError):
                probe._assert_no_m1n1_setup()
        with mock.patch.dict(sys.modules, {"m1n1.hw.pmu": object()}):
            with self.assertRaises(AssertionError):
                probe._assert_no_m1n1_setup()

    def test_safe_tty_whitelist(self) -> None:
        self.assertEqual(
            probe.assert_safe_tty("/dev/cu.usbmodemASIWIN0001"),
            "/dev/cu.usbmodemASIWIN0001",
        )
        for bad in (
            "/dev/disk0",
            "/dev/rdisk1s1",
            "/dev/null",
            "/dev/cu.usbmodem",
            "/dev/cu.usbmodem_nvme0",
            "/dev/tty.Bluetooth-Incoming-Port",
        ):
            with self.assertRaises(ValueError, msg=f"Should reject {bad}"):
                probe.assert_safe_tty(bad)

    def test_refuse_dev_output_path(self) -> None:
        with self.assertRaises(ValueError):
            probe._assert_safe_output_path(Path("/dev/disk0"))


class TestFirmwareAbiClassification(unittest.TestCase):
    """Verify Gate-0 firmware ABI classification across 12.3, 13.5, 14.x, 15.x, 26.x+."""

    def test_13_5_green(self) -> None:
        for fw in ("iBoot-8422.141.2", "iBoot-8422.141.2.700.1", "iBoot-8422.140.50.0.2"):
            res = probe.classify_firmware_abi(
                firmware_version=fw,
                system_firmware_version="mBoot-20457.1.29",
            )
            self.assertEqual(res["verdict"], "GREEN", f"Expected GREEN for {fw}")
            self.assertEqual(res["status"], "GREEN")
            self.assertEqual(res["initdata_builder"], "InitDataBuilderG14V13_5")
            self.assertEqual(res["compat_abi"], "13.5")
            self.assertIn("InitDataBuilderG14V13_5", res["reason"])
            self.assertEqual(res["system_firmware_macos"], "27.0")

    def test_12_3_yellow(self) -> None:
        for fw in ("iBoot-7459.101.2", "iBoot-7459.101.3", "12.3"):
            res = probe.classify_firmware_abi(firmware_version=fw)
            self.assertEqual(res["verdict"], "YELLOW", f"Expected YELLOW for {fw}")
            self.assertEqual(res["status"], "YELLOW")
            self.assertIn("12.3", res["reason"])

    def test_pre_13_5_other_yellow(self) -> None:
        for fw in ("iBoot-7459.121.3", "iBoot-8422.100.650", "iBoot-8422.121.1"):
            res = probe.classify_firmware_abi(firmware_version=fw)
            self.assertEqual(res["verdict"], "YELLOW", f"Expected YELLOW for {fw}")

    def test_14_plus_15_plus_red_action(self) -> None:
        for fw in (
            "iBoot-10151.1.1",
            "iBoot-10151.140.19",
            "iBoot-11881.1.1",
            "iBoot-11881.81.2",
            "iBoot-13822.1.2",
            "mBoot-20457.1.29",
            "14.6",
            "15.3",
        ):
            res = probe.classify_firmware_abi(firmware_version=fw)
            self.assertEqual(res["verdict"], "RED/ACTION", f"Expected RED/ACTION for {fw}")
            self.assertEqual(res["status"], "RED")
            self.assertIn("13.5", res["reason"])

    def test_missing_and_unknown_red_action(self) -> None:
        self.assertEqual(probe.classify_firmware_abi(None)["verdict"], "RED/ACTION")
        self.assertEqual(probe.classify_firmware_abi("weird-fw-string")["verdict"], "RED/ACTION")

    def test_fallback_sources(self) -> None:
        res = probe.classify_firmware_abi(None, os_version="13.5")
        self.assertEqual(res["verdict"], "GREEN")
        self.assertEqual(res["source"], "os-version")
        res2 = probe.classify_firmware_abi(None, iboot_version="iBoot-8422.141.2")
        self.assertEqual(res2["verdict"], "GREEN")
        self.assertEqual(res2["source"], "iboot-version")


class TestAdtParsingAndCarveouts(unittest.TestCase):
    """Verify binary ADT parsing, 6 carveouts, OPP table, IRQs, and PMGR ps_gfx lookup."""

    def test_mock_adt_binary_roundtrip_and_extraction(self) -> None:
        raw = probe.build_adt_binary(probe.build_mock_t8112_adt(core_mask_prop=0x0FF))
        adt = probe.parse_adt_binary(raw)
        report = probe.probe_from_adt(adt, read32_fn=None, mode="adt-dump", source="synthetic")

        self.assertTrue(report["gate0_verdict"]["ready_for_phase2_activation"])
        self.assertEqual(report["platform"]["model"], "Mac14,2")
        self.assertEqual(report["platform"]["chip_id"], 0x8112)
        self.assertEqual(report["platform"]["dram_size_gib"], 16.0)

        sgx = report["sgx"]
        self.assertEqual(sgx["compatible"], ["gpu,t8112"])
        self.assertEqual(sgx["regs"][0]["base"], 0x204000000)
        self.assertEqual(sgx["regs"][1]["base"], 0x204D00000)
        self.assertEqual(sgx["interrupts"], [697, 698, 699, 700, 713])
        self.assertEqual(sgx["sgx_fault_irq"], 697)
        self.assertTrue(sgx["ttbat_pfn_matches_gpu_region_base"])
        self.assertTrue(sgx["iboot_uat_carveouts_complete"])

        carveouts = sgx["carveouts"]
        self.assertEqual(
            set(carveouts.keys()),
            {"uat-ttbs", "uat-pagetables", "uat-handoff", "hw-data-a", "hw-data-b", "globals"},
        )
        self.assertEqual(carveouts["uat-ttbs"]["base"], 0xBFFFB8000)
        self.assertEqual(carveouts["uat-ttbs"]["size"], 0x4000)
        self.assertEqual(carveouts["uat-pagetables"]["base"], 0xBFFF78000)
        self.assertEqual(carveouts["uat-pagetables"]["size"], 0x40000)
        self.assertEqual(carveouts["uat-handoff"]["base"], 0xBFFF70000)
        self.assertEqual(carveouts["uat-handoff"]["size"], 0x4000)
        self.assertEqual(carveouts["hw-data-a"]["expected_v13_5_payload_size"], 0x421C)
        self.assertEqual(carveouts["hw-data-b"]["expected_v13_5_payload_size"], 0x1884)
        self.assertEqual(carveouts["globals"]["expected_v13_5_payload_size"], 0x12394)

        opp = sgx["opp_table"]
        self.assertEqual(opp["perf_state_count"], 9)
        self.assertEqual(opp["min_active_freq_mhz"], 444.0)
        self.assertEqual(opp["max_freq_mhz"], 1398.0)

        asc = report["gfx_asc"]
        self.assertEqual(asc["compatible"], ["iop,ascwrap-v4"])
        self.assertEqual(asc["regs"][0]["base"], 0x206400000)
        self.assertEqual(asc["interrupts"], [710, 709, 712, 711])
        self.assertEqual(asc["interrupt_roles"]["recv_not_empty"], 712)
        self.assertEqual(asc["interrupt_roles"]["recv_empty"], 711)
        self.assertEqual(len(asc["segments"]), 2)
        self.assertEqual(asc["segments"][0]["name"], "__TEXT")
        self.assertEqual(asc["segments"][0]["size"], 0x54000)
        self.assertEqual(asc["segments"][1]["name"], "__DATA")
        self.assertEqual(asc["segments"][1]["size"], 0x78000)

        pmgr = report["pmgr"]
        self.assertTrue(pmgr["present"])
        self.assertEqual(pmgr["ps_gfx"]["mmio_addr"], 0x23B700430)

        # Fallback core mask from ADT property when offline
        self.assertEqual(report["mmio_probe"]["core_mask_summary"]["active_cores"], 8)

    def test_real_captured_mac14_2_adt_if_present(self) -> None:
        if not LIVE_ADT_CACHE_PATH.is_file():
            self.skipTest(f"Live ADT cache not present at {LIVE_ADT_CACHE_PATH}")
        adt = probe.parse_adt_binary(LIVE_ADT_CACHE_PATH.read_bytes())
        report = probe.probe_from_adt(adt, read32_fn=None, mode="adt-dump", source=str(LIVE_ADT_CACHE_PATH))

        self.assertEqual(report["platform"]["model"], "Mac14,2")
        self.assertEqual(report["platform"]["chip_id"], 0x8112)
        self.assertEqual(report["platform"]["firmware_version"], "iBoot-8422.141.2")
        self.assertEqual(report["gate0_verdict"]["firmware_verdict"], "GREEN")
        self.assertTrue(report["gate0_verdict"]["ready_for_phase2_activation"])
        self.assertEqual(report["sgx"]["regs"][0]["base"], 0x204000000)
        self.assertEqual(report["gfx_asc"]["regs"][0]["base"], 0x206400000)
        self.assertEqual(report["pmgr"]["ps_gfx"]["mmio_addr"], 0x23B700430)
        self.assertEqual(report["sgx"]["carveouts"]["uat-ttbs"]["base"], 0xBFFFB8000)
        self.assertTrue(report["sgx"]["ttbat_pfn_matches_gpu_region_base"])
        self.assertEqual(report["sgx"]["opp_table"]["max_freq_mhz"], 1398.0)

    def test_mock_t8132_mac16_13_adt_roundtrip_and_embedded_iop_gfx_nub(self) -> None:
        raw = probe.build_adt_binary(probe.build_mock_t8132_adt(core_mask_prop=0x3FF))
        adt = probe.parse_adt_binary(raw)
        report = probe.probe_from_adt(adt, read32_fn=None, mode="adt-dump", source="synthetic:mac16_13")

        plat = report["platform"]
        self.assertEqual(plat["model"], "Mac16,13")
        self.assertEqual(plat["target_sub_type"], "J715AP")
        self.assertEqual(plat["chip_id"], 0x8132)
        self.assertEqual(plat["board_id"], 0x2E)
        self.assertEqual(plat["dram_base"], 0x10000000000)
        self.assertEqual(plat["dram_size_gib"], 16.0)

        sgx = report["sgx"]
        self.assertTrue(sgx["present"])
        self.assertEqual(sgx["compatible"], ["gpu,t8132"])
        self.assertEqual(sgx["regs"][0]["base"], 0x300000000)
        self.assertEqual(sgx["regs"][0]["size"], 0x4000000)
        self.assertEqual(sgx["regs"][1]["base"], 0x300D00000)
        self.assertEqual(sgx["regs"][1]["size"], 0x180000)
        self.assertEqual(sgx["sgx_fault_irq"], 975)
        self.assertEqual(sgx["has_kf"], 1)
        self.assertTrue(sgx["embedded_iop_gfx_nub"])
        self.assertTrue(sgx["ttbat_pfn_matches_gpu_region_base"])
        self.assertTrue(sgx["iboot_uat_carveouts_complete"])
        self.assertEqual(sgx["carveouts"]["uat-ttbs"]["base"], 0x103FFFB8000)
        self.assertEqual(sgx["carveouts"]["uat-pagetables"]["base"], 0x103FFF78000)
        self.assertEqual(sgx["carveouts"]["uat-handoff"]["base"], 0x103FFF70000)
        self.assertEqual(sgx["g16_extra_regions"]["gfx-shared-l2-region"]["base"], 0x103FFF74000)
        self.assertEqual(sgx["rtkit_private_vm_region_base"], 0xFFFFFC0000000000)

        opp = sgx["opp_table"]
        self.assertEqual(opp["perf_state_count"], 16)
        self.assertEqual(opp["min_active_freq_mhz"], 338.0)
        self.assertEqual(opp["max_freq_mhz"], 1470.0)

        # T8132 embeds iop-gfx-nub directly under /arm-io/sgx (no standalone /arm-io/gfx-asc)
        asc = report["gfx_asc"]
        self.assertTrue(asc["present"])
        self.assertTrue(asc["embedded_under_sgx"])
        self.assertEqual(asc["node_path"], "/arm-io/sgx/iop-gfx-nub")
        self.assertEqual(asc["role"], "GFX")

        pmgr = report["pmgr"]
        self.assertTrue(pmgr["present"])
        self.assertEqual(pmgr["ps_gfx"]["mmio_addr"], 0x380700430)

        cm = report["mmio_probe"]["core_mask_summary"]
        self.assertEqual(cm["active_cores"], 10)
        self.assertIn("Mac16,13", cm["sku_classification"])
        self.assertIn("G16G", cm["sku_classification"])


class TestPmgrClockGateAndSafeSgxRead(unittest.TestCase):
    """Verify read-only ps_gfx clock check prevents faulting unclocked SGX blocks."""

    def test_unclocked_ps_gfx_never_reads_sgx(self) -> None:
        adt = probe.parse_adt_binary(probe.build_adt_binary(probe.build_mock_t8112_adt()))
        for label, bad_ps_val in (
            ("PWRGATE", 0x00000300),
            ("CLKGATE", 0x00000044),
            ("RESET_ACTIVE", 0x800000FF),
            ("DEV_DISABLE_ACTIVE", 0x000004FF),
        ):
            # Trap-raising reader fails the test immediately if any SGX address is read
            def _guarded_read32(addr: int, ps_val: int = bad_ps_val) -> int:
                if addr == 0x23B700430:
                    return ps_val
                raise AssertionError(f"Must NOT read {addr:#x} when ps_gfx={ps_val:#x} ({label})")

            report = probe.probe_from_adt(adt, read32_fn=_guarded_read32, mode="mock")
            mmio = report["mmio_probe"]
            self.assertTrue(mmio["live_mmio_performed"])
            self.assertFalse(mmio["sgx_mmio_read"], f"SGX read should be skipped for {label}")
            self.assertIn("ps_gfx_not_active", mmio["sgx_mmio_skipped_reason"])
            self.assertEqual(mmio["sgx_registers"], {})

    def test_active_ps_gfx_reads_8core_and_10core_skus(self) -> None:
        adt = probe.parse_adt_binary(probe.build_adt_binary(probe.build_mock_t8112_adt()))

        rep8 = probe.probe_from_adt(
            adt,
            read32_fn=probe.build_mock_mmio_reader(ps_gfx_val=0x000000FF, core_mask_0=0x000000FF),
            mode="mock",
        )
        self.assertTrue(rep8["mmio_probe"]["sgx_mmio_read"])
        self.assertEqual(rep8["mmio_probe"]["core_mask_summary"]["active_cores"], 8)
        self.assertIn("8-core", rep8["mmio_probe"]["core_mask_summary"]["sku_classification"])
        self.assertEqual(rep8["mmio_probe"]["id_version_decoded"]["revision_str"], "B1")

        rep10 = probe.probe_from_adt(
            adt,
            read32_fn=probe.build_mock_mmio_reader(ps_gfx_val=0x000000FF, core_mask_0=0x000003FF),
            mode="mock",
        )
        self.assertTrue(rep10["mmio_probe"]["sgx_mmio_read"])
        self.assertEqual(rep10["mmio_probe"]["core_mask_summary"]["active_cores"], 10)
        self.assertIn("10-core", rep10["mmio_probe"]["core_mask_summary"]["sku_classification"])

    def test_t8132_mac16_13_mmio_active_and_clock_gated_plus_m4_skus(self) -> None:
        adt_m4 = probe.parse_adt_binary(probe.build_adt_binary(probe.build_mock_t8132_adt()))

        # Clock-gated ps_gfx on T8132 must never touch 0x300000000..0x304000000
        reader_gated = probe.build_mock_mmio_reader(
            ps_gfx_val=0x00000300,
            core_mask_0=0x3FF,
            ps_gfx_addr=0x380700430,
            sgx_base=0x300000000,
            sgx_size=0x04000000,
        )
        rep_gated = probe.probe_from_adt(adt_m4, read32_fn=reader_gated, mode="mock")
        self.assertFalse(rep_gated["mmio_probe"]["sgx_mmio_read"])
        self.assertIn("ps_gfx_not_active", rep_gated["mmio_probe"]["sgx_mmio_skipped_reason"])

        # Active ps_gfx on T8132 reads 10-core Mac16,13 G16G cleanly
        reader_active = probe.build_mock_mmio_reader(
            ps_gfx_val=0x000000FF,
            core_mask_0=0x3FF,
            id_version=0x10020000,
            id_counts_1=0x0001010A,
            ps_gfx_addr=0x380700430,
            sgx_base=0x300000000,
            sgx_size=0x04000000,
        )
        rep_active = probe.probe_from_adt(adt_m4, read32_fn=reader_active, mode="mock")
        self.assertTrue(rep_active["mmio_probe"]["sgx_mmio_read"])
        self.assertEqual(rep_active["mmio_probe"]["core_mask_summary"]["active_cores"], 10)
        self.assertIn("Mac16,13", rep_active["mmio_probe"]["core_mask_summary"]["sku_classification"])

        # Verify M4 Pro (T6040 G16S) and M4 Max (T6041 G16X) core mask classification
        cm_pro = probe.decode_sgx_core_mask(0x3FF, chip_id=0x6040, id_counts_1=0x0001020A)
        self.assertEqual(cm_pro["active_cores"], 10)
        self.assertEqual(cm_pro["clusters"], 2)
        self.assertIn("G16S", cm_pro["sku_classification"])

        cm_max = probe.decode_sgx_core_mask(0x3FF, chip_id=0x6041, id_counts_1=0x0001040A)
        self.assertEqual(cm_max["active_cores"], 10)
        self.assertEqual(cm_max["clusters"], 4)
        self.assertIn("Mac16,5", cm_max["sku_classification"])
        self.assertIn("G16X", cm_max["sku_classification"])


class TestCliExecution(unittest.TestCase):
    """Verify CLI --mock, --adt-dump, and --json-out end-to-end."""

    def test_cli_mock_and_json_out(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_json = Path(tmp) / "gate0.json"
            rc = probe.main(["--mock", "--mock-scenario", "green_13_5", "--json-out", str(out_json), "--quiet"])
            self.assertEqual(rc, 0)
            data = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(data["gate0_verdict"]["firmware_verdict"], "GREEN")
            self.assertTrue(data["mmio_probe"]["sgx_mmio_read"])
            summary = probe.format_human_summary(data)
            self.assertIn("InitDataBuilderG14V13_5", summary)
            self.assertIn("0x23b700430", summary)

    def test_cli_adt_dump_mode(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            adt_file = Path(tmp) / "mock.adt"
            adt_file.write_bytes(probe.build_adt_binary(probe.build_mock_t8112_adt(firmware_version="iBoot-11881.81.2")))
            out_json = Path(tmp) / "red.json"
            rc = probe.main(["--adt-dump", str(adt_file), "--json-out", str(out_json), "--quiet"])
            self.assertEqual(rc, 0)
            data = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(data["gate0_verdict"]["firmware_verdict"], "RED/ACTION")
            self.assertFalse(data["gate0_verdict"]["ready_for_phase2_activation"])
            self.assertFalse(data["mmio_probe"]["sgx_mmio_read"])

    def test_cli_mock_clock_gated_scenario(self) -> None:
        rc = probe.main(["--mock", "--mock-scenario", "clock_gated", "--quiet"])
        self.assertEqual(rc, 0)

    def test_cli_mock_t8132_mac16_13_scenario(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_json = Path(tmp) / "m4_gate0.json"
            rc = probe.main(["--mock", "--mock-scenario", "t8132_mac16_13", "--json-out", str(out_json), "--quiet"])
            self.assertEqual(rc, 0)
            data = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(data["platform"]["model"], "Mac16,13")
            self.assertEqual(data["platform"]["chip_id"], 0x8132)
            self.assertEqual(data["sgx"]["regs"][0]["base"], 0x300000000)
            self.assertTrue(data["mmio_probe"]["sgx_mmio_read"])
            self.assertEqual(data["mmio_probe"]["core_mask_summary"]["active_cores"], 10)


if __name__ == "__main__":
    unittest.main()
