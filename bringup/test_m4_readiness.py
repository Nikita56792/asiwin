#!/usr/bin/env python3
"""Unit tests for M4 tooling parity (`m4_live_l2.py`, `asiwin_tether.py`, `pack_boot_bin.py`)
and `tools/verify_m4_readiness.py` across Checks 1..6.
"""
from __future__ import annotations

import argparse
import ast
import json
import sys
import tempfile
import types
import unittest
from pathlib import Path

BRINGUP_DIR = Path(__file__).resolve().parent
W11_ROOT = BRINGUP_DIR.parent
TOOLS_DIR = W11_ROOT / "tools"
HYPERVISOR_DIR = W11_ROOT / "hypervisor"

for p in (BRINGUP_DIR, TOOLS_DIR, HYPERVISOR_DIR):
    if str(p) not in sys.path:
        sys.path.insert(0, str(p))

import asiwin_tether as tether  # noqa: E402
import m4_live_l2 as m4l2  # noqa: E402
import pack_boot_bin as pbb  # noqa: E402
import verify_m4_readiness as m4check  # noqa: E402


def _make_passing_fixture(root: Path) -> tuple[Path, Path, Path]:
    """Create a complete minimal passing (w11, m1n1, glass) tree for readiness checks."""
    w11 = root / "w11-m4"
    m1n1 = root / "m1n1-m4"
    glass = root / "Glass-m4"

    # 1. ACPI DSDTs + profiles.c + asi_acpi.h (all IRQs < 1020)
    acpi_tables = w11 / "firmware" / "AsiWinPkg" / "AcpiTables"
    acpi_tables.mkdir(parents=True)
    for fname, irq in (("DsdtT8132.asl", 713), ("DsdtT6040.asl", 704), ("DsdtT6041.asl", 999)):
        (acpi_tables / fname).write_text(
            f"DefinitionBlock (\"DSDT.aml\", \"DSDT\", 2, \"APPLE \", \"TEST\", 1) {{\n"
            f"  // Ignore commented IRQ {{ 2583 }}\n"
            f"  Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) {{ {irq} }}\n"
            f"}}\n",
            encoding="utf-8",
        )

    (w11 / "acpi" / "include").mkdir(parents=True)
    (w11 / "acpi" / "include" / "asi_acpi.h").write_text(
        "#define ASI_GIC_PLAT_COM0_SPI 713u\n#define ASI_GIC_PLAT_ANS0_SPI 712u\n",
        encoding="utf-8",
    )
    (w11 / "acpi" / "src").mkdir(parents=True)
    (w11 / "acpi" / "src" / "profiles.c").write_text(
        'static const asi_soc_topology profiles[] = {\n'
        '  { .name = "t8132-10c", .uart = { .irq = ASI_GIC_PLAT_COM0_SPI }, .stubs = { { .irq = 712u } } },\n'
        '  { .name = "t6040-14c", .uart = { .irq = 713u }, .stubs = { { .irq = 704u } } },\n'
        '  { .name = "t6041-16c", .uart = { .irq = 713u }, .stubs = { { .irq = 999u } } },\n'
        '};\n',
        encoding="utf-8",
    )

    # 2. Driver INFs, core SoC tables, and soc_profiles.json
    inf_contents = {
        "drivers/apple-ans/win/AppleAns.inf": "ACPI\\APPL8132\nACPI\\APPL6040\nACPI\\APPL6041\n",
        "drivers/apple-audio/win/AppleAudio.inf": "ACPI\\APA08132\nACPI\\APA06040\nACPI\\APA06041\n",
        "drivers/apple-camera/win/AppleCamera.inf": "ACPI\\APC08132\nACPI\\APC06040\nACPI\\APC06041\n",
        "drivers/apple-media/win/AppleMedia.inf": "ACPI\\APM08132\nACPI\\APM06040\nACPI\\APM06041\n",
        "drivers/apple-ane/win/AppleAne.inf": "ACPI\\APN08132\nACPI\\APN06040\nACPI\\APN06041\n",
        "drivers/apple-agx/win/AppleAgx.inf": "ACPI\\APG08132\nACPI\\APG06040\nACPI\\APG06041\n",
        "drivers/apple-power/win/ApplePower.inf": "ACPI\\APPL0006\nACPI\\APPL0007\nACPI\\APPL0008\nACPI\\APPL000C\n",
        "drivers/apple-input/win/AppleInput.inf": "ACPI\\APPL0004\n",
        "drivers/apple-wlan-bt/win/AppleWlanBt.inf": "PCI\\VEN_14E4&DEV_4434\nPCI\\VEN_14E4&DEV_5F72\n",
        "drivers/apple-wlan-bt/win_bt/AppleBt.inf": "PCI\\VEN_14E4&DEV_5F72\n",
    }
    for rel, txt in inf_contents.items():
        p = w11 / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(txt, encoding="utf-8")

    for rel in (
        "drivers/apple-ans/core/ans_soc.c",
        "drivers/apple-power/core/apple_dvfs_pep.c",
        "drivers/apple-agx/core/agx_hw_profile.c",
        "drivers/apple-ane/core/apple_ane_soc.c",
        "drivers/apple-media/core/apple_media_soc.c",
    ):
        p = w11 / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text("/* T8132 T6040 T6041 */\nstatic const int ids[] = { 0x8132, 0x6040, 0x6041 };\n", encoding="utf-8")

    (w11 / "hardware").mkdir(parents=True)
    (w11 / "hardware" / "soc_profiles.json").write_text(
        json.dumps(
            {
                "socs": {
                    "t8132": {"chip_id": "0x8132"},
                    "t6040": {"chip_id": "0x6040"},
                    "t6041": {"chip_id": "0x6041"},
                }
            }
        ),
        encoding="utf-8",
    )

    # 3. m1n1-m4 invariants
    (m1n1 / "src" / "hv").mkdir(parents=True)
    (m1n1 / "src" / "cpufreq.c").write_text(
        "void cpufreq_init(int chip) {\n  switch (chip) {\n  case T8132:\n  case T6040:\n  case T6041:\n    break;\n  }\n}\n",
        encoding="utf-8",
    )
    (m1n1 / "src" / "pcie.c").write_text(
        'static const char *compats[] = { "apcie,t6040", "apcie,t6041" };\n',
        encoding="utf-8",
    )
    (m1n1 / "src" / "hv" / "hv_win.h").write_text(
        "static inline bool hv_win_accel_mmio_allowed(u32 chip_id, u64 base, u64 size) {\n"
        "  if (chip_id == 0x8132u || chip_id == 0x6040u || chip_id == 0x6041u) return true;\n"
        "  return false;\n"
        "}\n",
        encoding="utf-8",
    )
    (m1n1 / "src" / "hv" / "hv_vm.c").write_text(
        "void hv_pt_init(void) {\n  u64 vtcr = FIELD_PREP(VTCR_PS, 3);\n  vtcr &= ~VTCR_S2PIE;\n}\n"
        'void log_abort(void) { printf("DFSC=0x10\\n"); }\n',
        encoding="utf-8",
    )
    (m1n1 / "src" / "hv" / "hv_win_xhci.c").write_text(
        "void hv_win_xhci_init(void) {\n  u32 skip_mask = 1u;\n}\n",
        encoding="utf-8",
    )

    # 4. Glass-m4 invariants
    gcore = glass / "drivers" / "AppleAgxWddm" / "core"
    gcore.mkdir(parents=True)
    (gcore / "agxw_contract.h").write_text(
        "#define AGXW_G16_DRIVER_START UINT64_C(0x1000000000)\n"
        "#define AGXW_G16_DRIVER_END   UINT64_C(0x1800000000)\n",
        encoding="utf-8",
    )
    (gcore / "agxw_contract.c").write_text(
        "int agxw_va_layout_from_params(uint32_t gpu_generation, uint64_t vm_start,\n"
        "                               uint64_t vm_end, uint64_t vm_kernel_min_size,\n"
        "                               struct agxw_va_layout *out) {\n"
        "  uint64_t drv_start, drv_end;\n"
        "  if (gpu_generation == 16u) {\n"
        "    drv_start = AGXW_G16_DRIVER_START;\n"
        "    drv_end = AGXW_G16_DRIVER_END;\n"
        "  } else {\n"
        "    drv_start = AGXW_J813_DRIVER_START;\n"
        "    drv_end = AGXW_J813_DRIVER_END;\n"
        "  }\n"
        "  if (vm_start > drv_start || drv_end > vm_end) return -1;\n"
        "  return 0;\n"
        "}\n",
        encoding="utf-8",
    )
    (gcore / "agxw_agx3_params.c").write_text(
        "int check_chip(uint32_t chip_id) {\n"
        "  return chip_id == 0x8132u || chip_id == 0x6040u || chip_id == 0x6041u;\n"
        "}\n",
        encoding="utf-8",
    )

    # 5. setup_win11_boot_entry.py (clean 1TR generator)
    (w11 / "tools" / "boot_entry").mkdir(parents=True)
    (w11 / "tools" / "boot_entry" / "setup_win11_boot_entry.py").write_text(
        'def render_step2_script(**kwargs):\n'
        '    return "#!/bin/sh\\nmd5 -q \\"$boot_bin\\"\\n"\n'
        'def render_step2_launcher_sh():\n'
        '    return "#!/bin/sh\\nexec /bin/sh step2.sh\\n"\n'
        'def render_root_step2_wrapper():\n'
        '    return "#!/bin/sh\\nexec step2.sh\\n"\n',
        encoding="utf-8",
    )

    # 6. bringup/m4_live_l2.py + bringup/test_m4_readiness.py
    (w11 / "bringup").mkdir(parents=True)
    (w11 / "bringup" / "m4_live_l2.py").write_text(
        'import sys\n'
        'def _guard():\n'
        '    assert "m1n1.setup" not in sys.modules\n'
        '    assert "m1n1.hw.pmu" not in sys.modules\n'
        'SOCS = ("t8132", "t6040", "t6041")\n'
        'FLAGS = ("--enable-vgic-direct-icc", "0x02000000", "--adt-dump")\n',
        encoding="utf-8",
    )
    (w11 / "bringup" / "test_m4_readiness.py").write_text("def test_ok(): pass\n", encoding="utf-8")

    return w11, m1n1, glass


class TestM4LiveL2Parity(unittest.TestCase):
    def test_check12_ast_and_runtime_guard(self) -> None:
        src = (BRINGUP_DIR / "m4_live_l2.py").read_text(encoding="utf-8")
        tree = ast.parse(src)
        banned = {"m1n1.setup", "m1n1.hw.pmu"}
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    self.assertNotIn(alias.name, banned)
            elif isinstance(node, ast.ImportFrom):
                self.assertNotIn(node.module or "", banned)

        self.assertNotIn("m1n1.setup", sys.modules)
        m4l2._assert_no_m1n1_setup()
        sys.modules["m1n1.setup"] = types.ModuleType("m1n1.setup")
        try:
            with self.assertRaises(AssertionError):
                m4l2._assert_no_m1n1_setup()
        finally:
            sys.modules.pop("m1n1.setup", None)

    def test_detect_m4_soc_from_adt_all_variants(self) -> None:
        def fake_adt(chip_id: int, cpu_count: int) -> dict[str, object]:
            cpus = {f"cpu{i}": {} for i in range(cpu_count)}
            return {"/chosen": {"chip_id": chip_id}, "/cpus": cpus}

        self.assertEqual(m4l2.detect_m4_soc_from_adt(fake_adt(0x8132, 10)), "t8132")
        self.assertEqual(m4l2.detect_m4_soc_from_adt(fake_adt(0x6040, 14)), "t6040")
        self.assertEqual(m4l2.detect_m4_soc_from_adt(fake_adt(0x6040, 12)), "t6040-12c")
        self.assertEqual(m4l2.detect_m4_soc_from_adt(fake_adt(0x6041, 16)), "t6041")
        self.assertEqual(m4l2.detect_m4_soc_from_adt(fake_adt(0x6041, 14)), "t6041-14c")

    def test_render_guest_dts_t8132_t6040_t6041_and_vgic_direct_icc_flag(self) -> None:
        for soc, expected_cpus in (("t8132", 10), ("t6040", 14), ("t6040-12c", 12), ("t6041", 16)):
            dts = m4l2.render_guest_dts(
                soc=soc,
                guest_ram_base=0x10010000000,
                guest_ram_size=8 * m4l2.GIB,
                fb_base=0x10FFE000000,
                fb_w=3024,
                fb_h=1964,
                fb_stride=3024 * 4,
            )
            self.assertIn("0x50 0x0", dts)  # 42-bit vGIC Dist 0x5000000000
            self.assertIn("0x51 0x0", dts)  # 42-bit vGIC Redist 0x5100000000
            self.assertEqual(dts.count('device_type = "cpu";'), expected_cpus)
            if m4l2.DTC.is_file():
                dtb = m4l2.build_guest_dtb(
                    soc=soc,
                    guest_ram_base=0x10010000000,
                    guest_ram_size=8 * m4l2.GIB,
                    fb_base=0x10FFE000000,
                    fb_w=3024,
                    fb_h=1964,
                    fb_stride=3024 * 4,
                )
                self.assertEqual(dtb[:4], b"\xd0\x0d\xfe\xed")

        ns_default = argparse.Namespace(flags=0xF, enable_tpm=False, media=False, ane=False, enable_vgic_direct_icc=False)
        self.assertEqual(m4l2.resolve_hv_win_flags(ns_default), 0xF)

        ns_icc = argparse.Namespace(flags=0xF, enable_tpm=False, media=False, ane=False, enable_vgic_direct_icc=True)
        self.assertEqual(m4l2.resolve_hv_win_flags(ns_icc), 0x0200000F)

        ap = m4l2.build_arg_parser()
        parsed = ap.parse_args(["boot-uefi", "--soc", "t6040", "--enable-vgic-direct-icc"])
        self.assertEqual(parsed.soc, "t6040")
        self.assertTrue(parsed.enable_vgic_direct_icc)
        self.assertEqual(m4l2.resolve_hv_win_flags(parsed), 0x02000000)

    def test_adt_dump_helper_writes_binary_and_soc_profile_summary(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_bin = Path(td) / "live_t6040_adt.bin"

            class FakeIface:
                def readmem(self, _addr: int, _size: int) -> bytes:
                    return b"FAKE_ADT_BINARY_PAYLOAD"

            ba = types.SimpleNamespace(
                devtree=0x800100000,
                virt_base=0x800000000,
                phys_base=0x10000000000,
                devtree_size=23,
                mem_size=24 * m4l2.GIB,
            )
            fake_adt = {
                "/": {"model": b"Mac16,7\x00", "target-type": b"J616s\x00", "serial-number": b"SYNTHETIC123\x00"},
                "/chosen": {"chip_id": 0x6040},
                "/cpus": {f"cpu{i}": {} for i in range(14)},
                "/arm-io/aic": {"compatible": b"aic,3\x00", "reg": [(0x502400000, 0x1CC000)]},
            }

            _adt, summary = m4l2.dump_live_adt(FakeIface(), ba, out_bin, load_adt_fn=lambda _b: fake_adt)
            self.assertTrue(out_bin.is_file())
            self.assertEqual(out_bin.read_bytes(), b"FAKE_ADT_BINARY_PAYLOAD")
            summary_path = Path(str(out_bin) + ".soc_profile.json")
            self.assertTrue(summary_path.is_file())
            loaded = json.loads(summary_path.read_text(encoding="utf-8"))
            self.assertEqual(loaded["detected_profile"], "t6040")
            self.assertEqual(loaded["chip_id"], "0x6040")
            self.assertEqual(loaded["cpus_detected"], 14)
            self.assertNotIn("SYNTHETIC123", summary_path.read_text(encoding="utf-8"))

            with self.assertRaises(ValueError):
                m4l2.assert_safe_output_path("/dev/null", "adt-dump")


class TestTetherAndPackM4Parity(unittest.TestCase):
    def test_tether_plans_and_pack_boot_bin_for_t8132_t6040_t6041(self) -> None:
        for soc, expected_cpus, expected_chip in (
            ("t8132", 10, "0x8132"),
            ("t6040", 14, "0x6040"),
            ("t6041", 16, "0x6041"),
        ):
            plan = tether.build_load_plan(soc, mode="selftest")
            self.assertEqual(plan["target"]["chip_id"], expected_chip)
            self.assertEqual(plan["target"]["cpus"], expected_cpus)
            self.assertEqual(plan["target"]["pa_bits"], 42)
            self.assertEqual(plan["dram"]["base"], "0x10000000000")

            img, man = pbb.pack_boot_image(b"M1N1" * 1024, b"UEFI" * 1024, soc)
            self.assertEqual(man.soc_name, soc)
            vman, _, _ = pbb.verify_and_unpack(img)
            self.assertEqual(vman.chip_id, int(expected_chip, 16))


class TestM4ReadinessVerifier(unittest.TestCase):
    def test_synthetic_passing_tree_and_all_negative_fault_injections(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            w11, m1n1, glass = _make_passing_fixture(root)

            rep = m4check.run_all_checks(
                w11_root=w11,
                m1n1_root=m1n1,
                glass_root=glass,
                require_external=True,
            )
            self.assertTrue(rep["ok"], msg=json.dumps(rep, indent=2))
            self.assertEqual(rep["passed"], 6)
            self.assertEqual(
                m4check.main(["--w11-root", str(w11), "--m1n1-root", str(m1n1), "--glass-root", str(glass), "--require-external"]),
                0,
            )

            # Negative Check 1: IRQ >= 1020 in DsdtT6040.asl
            asl = w11 / "firmware" / "AsiWinPkg" / "AcpiTables" / "DsdtT6040.asl"
            orig_asl = asl.read_text(encoding="utf-8")
            asl.write_text(orig_asl.replace("704", "1020"), encoding="utf-8")
            self.assertFalse(m4check.check_1_acpi_irqs_under_1020(w11).ok)
            asl.write_text(orig_asl, encoding="utf-8")

            # Negative Check 2: missing APPL6040 in AppleAns.inf
            ans_inf = w11 / "drivers" / "apple-ans" / "win" / "AppleAns.inf"
            orig_inf = ans_inf.read_text(encoding="utf-8")
            ans_inf.write_text(orig_inf.replace("APPL6040", "APPL9999"), encoding="utf-8")
            self.assertFalse(m4check.check_2_m4_infs_and_soc_profiles(w11).ok)
            ans_inf.write_text(orig_inf, encoding="utf-8")

            # Negative Check 3: missing S2PIE in hv_vm.c and skip_mask != 1u
            vm_c = m1n1 / "src" / "hv" / "hv_vm.c"
            orig_vm = vm_c.read_text(encoding="utf-8")
            vm_c.write_text(orig_vm.replace("S2PIE", "NOP"), encoding="utf-8")
            self.assertFalse(m4check.check_3_m1n1_m4_invariants(m1n1, require_external=True).ok)
            vm_c.write_text(orig_vm, encoding="utf-8")

            # Negative Check 4: missing 0x6040 in agxw_agx3_params.c
            params_c = glass / "drivers" / "AppleAgxWddm" / "core" / "agxw_agx3_params.c"
            orig_params = params_c.read_text(encoding="utf-8")
            params_c.write_text(orig_params.replace("0x6040u", "0x9999u"), encoding="utf-8")
            self.assertFalse(m4check.check_4_glass_m4_invariants(glass, require_external=True).ok)
            params_c.write_text(orig_params, encoding="utf-8")

            # Negative Check 5: banned shasum in setup_win11_boot_entry.py
            be = w11 / "tools" / "boot_entry" / "setup_win11_boot_entry.py"
            orig_be = be.read_text(encoding="utf-8")
            be.write_text(orig_be.replace("md5 -q", "shasum -a 256"), encoding="utf-8")
            self.assertFalse(m4check.check_5_boot_entry_1tr_safety(w11).ok)
            be.write_text(orig_be, encoding="utf-8")

            # Negative Check 6: banned import m1n1.setup in m4_live_l2.py
            l2 = w11 / "bringup" / "m4_live_l2.py"
            orig_l2 = l2.read_text(encoding="utf-8")
            l2.write_text("import m1n1.setup\n" + orig_l2, encoding="utf-8")
            self.assertFalse(m4check.check_6_m4_live_l2_check12_and_tests(w11).ok)
            l2.write_text(orig_l2, encoding="utf-8")

    def test_real_w11_owned_checks_5_and_6_pass(self) -> None:
        c5 = m4check.check_5_boot_entry_1tr_safety(W11_ROOT)
        self.assertTrue(c5.ok, msg=str(c5.errors))
        c6 = m4check.check_6_m4_live_l2_check12_and_tests(W11_ROOT)
        self.assertTrue(c6.ok, msg=str(c6.errors))


if __name__ == "__main__":
    unittest.main()
