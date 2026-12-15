#!/usr/bin/env python3
"""Comprehensive positive & negative regression tests for AsiWin Platform ABI,
codegen synchronization (tools/gen_platform_abi.py), and Tier-0 verifier
Checks 11/16/17/18 patch fallback + Checks 19..23 (tools/verify_specs.py).
"""
from __future__ import annotations

import copy
import json
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

W11_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = W11_ROOT / "tools"
HYPERVISOR_DIR = W11_ROOT / "hypervisor"

if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
if str(HYPERVISOR_DIR) not in sys.path:
    sys.path.insert(0, str(HYPERVISOR_DIR))

import gen_platform_abi as gpa  # noqa: E402
import verify_specs as vs  # noqa: E402
import asiwin_platform_abi_gen as py_abi  # noqa: E402


# ---------------------------------------------------------------------------
# 1. SSOT specs/platform_abi.json Schema & Mathematical Invariants
# ---------------------------------------------------------------------------

def test_platform_abi_json_schema_and_all_hvcs() -> None:
    spec = gpa.load_platform_abi()
    assert spec["schema_version"] == 1
    assert gpa.validate_platform_abi(spec) == []

    by_id = {int(e["id"], 0): e for e in spec["hvc_registry"]}
    expected_hvcs = {
        0xC6000000: "WEL2_VERSION_ID",
        0xC6000004: "WEL2_CONSOLE_WRITE_ID",
        0xC6000008: "WEL2_ANS_RESET_ID",
        0xC6000009: "WEL2_DISPLAY_BRIGHTNESS_ID",
        0xC600000A: "WEL2_KBD_BACKLIGHT_ID",
        0xC600000B: "WEL2_AOP_MIC_CTRL_ID",
        0xC600000C: "WEL2_VLINK_WRITE",
        0xC600000D: "WEL2_VLINK_READ",
        0xC600000E: "WEL2_VLINK_STATUS",
        0xC6000010: "HV_WIN_HVC_VMID_QUERY",
        0x86000010: "HV_WIN_HVC_VMID_QUERY_32",
        0xC6000011: "HV_WIN_HVC_UAT_TLBI_ASID",
        0xC6000012: "HV_WIN_HVC_UAT_TLBI_VA",
        0xC6000013: "HV_WIN_HVC_UAT_TLBI_ALL",
        0xC6000020: "WEL2_PCIE_DART_MAP",
        0xC6000021: "WEL2_PCIE_DART_UNMAP",
        0xC6000022: "WEL2_PCIE_DART_INFO",
        0xC6000030: "HV_WIN_HVC_USB_RECYCLE",
        0xC6000031: "HV_WIN_HVC_USB_STATUS",
        0xC6000034: "HV_WIN_HVC_AGX_INFO",
        0xC6000035: "HV_WIN_HVC_AGX_PS_GFX",
        0xC6000036: "HV_WIN_HVC_CAM_INFO",
        0xC6000037: "HV_WIN_HVC_SLEEP_CTRL",
        0xC6000038: "HV_WIN_HVC_TPM_NV",
        0xC6000039: "HV_WIN_HVC_CAM_CTRL",
        0xC600003A: "HV_WIN_HVC_PMC_FLOOR",
        0xC600003B: "HV_WIN_HVC_ANE_INFO",
        0xC600003C: "HV_WIN_HVC_ANE_CTRL",
        0xC6000040: "HV_WIN_HVC_NVRAM",
        0xC6000041: "HV_WIN_HVC_BLACKBOX",
        0xC6000042: "HV_WIN_HVC_BOOT_HEALTH",
        0xC6000043: "HV_WIN_HVC_NV2_CTRL",
    }
    assert set(by_id.keys()) == set(expected_hvcs.keys())
    for hid, cname in expected_hvcs.items():
        assert by_id[hid]["name"] == cname

    # 0xC6000039 Camera ISP ONLY; 0xC6000040 NVRAM w/ ASI_NVVARS_RUNTIME_HVC_ID
    assert by_id[0xC6000039]["subsystem"] == "camera_isp"
    assert "ASI_NVVARS_RUNTIME_HVC_ID" not in by_id[0xC6000039]["aliases"]
    assert by_id[0xC6000040]["subsystem"] == "nvram_auth"
    assert "ASI_NVVARS_RUNTIME_HVC_ID" in by_id[0xC6000040]["aliases"]


def test_hv_win_flags_and_boot_profiles_exact_bitmath() -> None:
    spec = gpa.load_platform_abi()
    bits = {e["name"]: int(e["bit"]) for e in spec["hv_win_flags"]["bits"]}
    assert bits["HV_WIN_FLAG_THIN_EL2_WX"] == 28
    assert bits["HV_WIN_FLAG_NV2_NESTED"] == 29
    assert bits["HV_WIN_FLAG_NV2_VBS"] == 30
    assert bits["HV_WIN_FLAG_NVRAM_AUTH"] == 31
    assert bits["HV_WIN_FLAG_ANS_LBA_FIREWALL"] == 32
    assert bits["HV_WIN_FLAG_DMA_DART_LOCKDOWN"] == 33
    assert bits["HV_WIN_FLAG_BLACKBOX_RAMOOPS"] == 34

    profiles = {k: int(v["win_flags"], 0) for k, v in spec["boot_profiles"].items()}
    assert profiles["wave11"] == 0x0000000001CF13BF
    assert profiles["wave11_direct_icc"] == 0x0000000003CF13BF
    assert profiles["wave12_gaming_wx"] == 0x0000000793CF13BF
    assert profiles["wave13_security_nv2"] == 0x00000007F3CF13BF

    assert (profiles["wave11_direct_icc"] ^ profiles["wave11"]) == (1 << 25)
    assert (profiles["wave13_security_nv2"] ^ profiles["wave12_gaming_wx"]) == ((1 << 29) | (1 << 30))


def test_asiboot0_vault_mmio_and_spi_contracts() -> None:
    spec = gpa.load_platform_abi()
    am = spec["asiboot0_manifest"]
    assert am["magic"] == "ASIBOOT0"
    assert am["header_size"] == 160
    assert am["header_crc32_offset"] == 80
    mf_map = {e["name"]: int(e["bit"]) for e in am["manifest_flags"]}
    assert mf_map["FLAG_ED25519_SIG"] == 3
    assert mf_map["FLAG_AB_SLOT_META"] == 4
    assert all(0 <= b <= 15 for b in mf_map.values())
    assert am["extensions"]["MTPFW000"]["size"] == 72
    assert am["extensions"]["BGRTBMP0"]["size"] == 72
    assert am["extensions"]["ASISIG00"]["size"] == 160

    vault = spec["el2_vault"]
    assert vault["gpt_type_guid"] == "A51E1200-BA07-4F7D-8C2A-E127A0170001"
    assert vault["volume_name"] == "ASIWIN_EL2_VAULT"
    assert vault["size_bytes"] == 67108864
    assert vault["header_magic"] == "ASIVAULT"

    mmio = spec["fixed_mmio_and_spi"]["mmio"]
    assert int(mmio["TPM0"]["base"], 0) == 0x0F4000000
    assert int(mmio["TPM0"]["size"], 0) == 0x5000
    assert int(mmio["SENR"]["base"], 0) == 0x0F4008000
    assert int(mmio["SENR"]["size"], 0) == 0x1000
    assert int(mmio["SENR"]["wave11_registers"]["THERM_CAP_PCT"], 0) == 0x68
    assert int(mmio["SENR"]["wave11_registers"]["STANDBY_FLOOR"], 0) == 0x6C
    assert int(mmio["SENR"]["wave11_registers"]["SENR_CAPS"], 0) == 0x70
    assert int(mmio["CPPC"]["base"], 0) == 0x0F4009000
    assert int(mmio["VUART0"]["base"], 0) == 0x0F400C000

    spi = spec["fixed_mmio_and_spi"]["spi"]
    assert spi == {"AGX0_SPI": 714, "CAM0_SPI": 715, "GED0_SPI": 716, "VUART0_SPI": 717}
    assert spec["fixed_mmio_and_spi"]["gpu_vmid"]["agx_uat_tlbi_reserved_vmid"] == 0


def test_validate_platform_abi_rejects_corrupted_specs() -> None:
    base = gpa.load_platform_abi()

    # 1. Duplicate HVC ID
    s1 = copy.deepcopy(base)
    s1["hvc_registry"].append({
        "id": "0xC6000039",
        "name": "HV_WIN_HVC_BOGUS",
        "aliases": [],
        "subsystem": "rogue",
        "wave": "wave12",
        "description": "bogus",
    })
    assert any("Duplicate HVC ID" in e for e in gpa.validate_platform_abi(s1))

    # 2. High-16 ASIBOOT0 manifest flag bit
    s2 = copy.deepcopy(base)
    s2["asiboot0_manifest"]["manifest_flags"].append({
        "bit": 16,
        "name": "FLAG_BAD_HIGH",
        "description": "illegal high-16 flag",
    })
    assert any("low-16-only" in e for e in gpa.validate_platform_abi(s2))

    # 3. Boot profile bitmask drift
    s3 = copy.deepcopy(base)
    s3["boot_profiles"]["wave12_gaming_wx"]["win_flags"] = "0x0000000000000001"
    assert any("Boot profile wave12_gaming_wx" in e for e in gpa.validate_platform_abi(s3))


# ---------------------------------------------------------------------------
# 2. Codegen Sync, C Header Safety & Drift Detection (Check 20)
# ---------------------------------------------------------------------------

def test_codegen_check_passes_on_live_repo() -> None:
    ok, errors = gpa.check_targets()
    assert ok, f"Unexpected drift: {errors}"

    res = vs.check_20_platform_abi_codegen_sync()
    assert res.ok, f"Check 20 failed: {res.errors}"

    proc = subprocess.run(
        [sys.executable, str(TOOLS_DIR / "gen_platform_abi.py"), "--check"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr


def test_generated_c_headers_zero_fpu_zero_banned_and_compile_clean() -> None:
    for rel in gpa.C_HEADER_TARGETS:
        p = W11_ROOT / rel
        assert p.is_file(), f"Missing generated header {rel}"
        txt = p.read_text(encoding="utf-8")
        assert gpa.verify_c_header_safety(txt, rel) == []

    cc = shutil.which("cc")
    if cc:
        cmds = [
            [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsyntax-only", "-x", "c", str(W11_ROOT / gpa.TARGET_EL2_H)],
            [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsyntax-only", "-x", "c", str(W11_ROOT / gpa.TARGET_WDK_H)],
            [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-DASIWIN_ABI_NO_EDK2_BASE", "-DSTATIC_ASSERT=_Static_assert",
                "-fsyntax-only", "-x", "c", str(W11_ROOT / gpa.TARGET_UEFI_H),
            ],
        ]
        for cmd in cmds:
            proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
            assert proc.returncode == 0, f"Compile check failed for {cmd[-1]}:\n{proc.stderr}"


def test_generated_python_module_parity() -> None:
    spec = gpa.load_platform_abi()
    assert py_abi.SCHEMA_VERSION == 1
    assert py_abi.HV_WIN_HVC_CAM_CTRL == 0xC6000039
    assert py_abi.HV_WIN_HVC_NVRAM == 0xC6000040
    assert py_abi.ASI_NVVARS_RUNTIME_HVC_ID == 0xC6000040
    assert py_abi.HV_WIN_HVC_BLACKBOX == 0xC6000041
    assert py_abi.HV_WIN_HVC_BOOT_HEALTH == 0xC6000042
    assert py_abi.HV_WIN_HVC_NV2_CTRL == 0xC6000043
    assert py_abi.HV_WIN_HVC_VMID_QUERY_32 == 0x86000010
    assert py_abi.BOOT_PROFILES == {
        k: int(v["win_flags"], 0) for k, v in spec["boot_profiles"].items()
    }
    assert py_abi.EL2_VAULT_GPT_TYPE_GUID == "A51E1200-BA07-4F7D-8C2A-E127A0170001"
    assert py_abi.EL2_VAULT_SIZE_BYTES == 67108864
    assert py_abi.ASIBOOT0_FLAG_ED25519_SIG == (1 << 3)
    assert py_abi.ASIBOOT0_FLAG_AB_SLOT_META == (1 << 4)
    assert py_abi.ASIBOOT0_EXT_ASISIG00_SIZE == 160
    assert (py_abi.AGX0_SPI, py_abi.CAM0_SPI, py_abi.GED0_SPI, py_abi.VUART0_SPI) == (714, 715, 716, 717)


def test_check_20_catches_header_drift_and_cli_exits_nonzero(tmp_path: Path) -> None:
    spec_copy = tmp_path / "specs" / "platform_abi.json"
    spec_copy.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(gpa.DEFAULT_SPEC_PATH, spec_copy)

    # Clean generation in temp workspace passes
    gpa.generate_targets(spec_path=spec_copy, repo_root=tmp_path)
    res_ok = vs.check_20_platform_abi_codegen_sync(platform_abi_path=spec_copy, repo_root=tmp_path)
    assert res_ok.ok, res_ok.errors

    # Inject subtle 1-line header drift into hv_win_abi_gen.h
    el2_hdr = tmp_path / gpa.TARGET_EL2_H
    el2_hdr.write_text(
        el2_hdr.read_text(encoding="utf-8").replace("0xC6000040ULL", "0xC6000039ULL", 1),
        encoding="utf-8",
    )
    res_drift = vs.check_20_platform_abi_codegen_sync(platform_abi_path=spec_copy, repo_root=tmp_path)
    assert not res_drift.ok
    assert any("drift" in e.lower() and "hv_win_abi_gen.h" in e for e in res_drift.errors)

    # CLI --check MUST exit non-zero on drift
    proc = subprocess.run(
        [
            sys.executable,
            str(TOOLS_DIR / "gen_platform_abi.py"),
            "--check",
            "--spec",
            str(spec_copy),
            "--root",
            str(tmp_path),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode != 0
    assert "hv_win_abi_gen.h" in proc.stderr

    # Inject forbidden FPU token in WDK header -> caught as both safety violation & drift
    gpa.generate_targets(spec_path=spec_copy, repo_root=tmp_path)
    wdk_hdr = tmp_path / gpa.TARGET_WDK_H
    wdk_hdr.write_text(wdk_hdr.read_text(encoding="utf-8") + "\n/* bad float token */\n", encoding="utf-8")
    res_fpu = vs.check_20_platform_abi_codegen_sync(platform_abi_path=spec_copy, repo_root=tmp_path)
    assert not res_fpu.ok
    assert any("FPU" in e for e in res_fpu.errors)


# ---------------------------------------------------------------------------
# 3. Check 19 HVC Registry Collision & Unregistered Macro Detection
# ---------------------------------------------------------------------------

def test_check_19_catches_0xC6000039_nvram_collision(tmp_path: Path) -> None:
    fw_dir = tmp_path / "firmware" / "AsiWinPkg" / "Drivers" / "AsiWinNvVarsDxe"
    fw_dir.mkdir(parents=True)
    # Synthetic regression: NVRAM colliding with Camera ISP on 0xC6000039
    (fw_dir / "AsiWinNvVarsFormat.h").write_text(
        "#define ASI_NVVARS_RUNTIME_HVC_ID 0xC6000039ULL\n",
        encoding="utf-8",
    )
    el2_dir = tmp_path / "hypervisor" / "el2_security"
    el2_dir.mkdir(parents=True)
    (el2_dir / "cam_ctrl.h").write_text(
        "#define HV_WIN_HVC_CAM_CTRL 0xC6000039ULL\n",
        encoding="utf-8",
    )

    res = vs.check_19_hvc_registry_collision_and_parity(
        platform_abi_path=gpa.DEFAULT_SPEC_PATH,
        scan_roots=[tmp_path / "firmware", el2_dir],
        m1n1_patch_path=tmp_path / "nonexistent.patch",
    )
    assert not res.ok
    assert any(
        "0xC6000039" in e and "ASI_NVVARS_RUNTIME_HVC_ID" in e and "HV_WIN_HVC_CAM_CTRL" in e
        for e in res.errors
    ), f"Expected explicit 0xC6000039 collision error, got: {res.errors}"

    # Fixing AsiWinNvVarsFormat.h to 0xC6000040ULL makes Check 19 PASS cleanly
    (fw_dir / "AsiWinNvVarsFormat.h").write_text(
        "#define ASI_NVVARS_RUNTIME_HVC_ID 0xC6000040ULL\n",
        encoding="utf-8",
    )
    res_fixed = vs.check_19_hvc_registry_collision_and_parity(
        platform_abi_path=gpa.DEFAULT_SPEC_PATH,
        scan_roots=[tmp_path / "firmware", el2_dir],
        m1n1_patch_path=tmp_path / "nonexistent.patch",
    )
    assert res_fixed.ok, res_fixed.errors


def test_check_19_catches_unregistered_hvc_and_symbolic_collision(tmp_path: Path) -> None:
    drv_dir = tmp_path / "drivers"
    drv_dir.mkdir()
    (drv_dir / "rogue.h").write_text(
        "#define ROGUE_UNREGISTERED_HVC 0xC600003FULL\n"
        "#define ROGUE_ALIAS_ON_CAM 0xC6000039ULL\n"
        "#define ASI_NVVARS_RUNTIME_HVC_ID HV_WIN_HVC_CAM_CTRL\n",
        encoding="utf-8",
    )
    res = vs.check_19_hvc_registry_collision_and_parity(
        platform_abi_path=gpa.DEFAULT_SPEC_PATH,
        scan_roots=[drv_dir],
        m1n1_patch_path=tmp_path / "nonexistent.patch",
    )
    assert not res.ok
    assert any("0xC600003F" in e and "Unregistered" in e for e in res.errors)
    assert any("ROGUE_ALIAS_ON_CAM" in e and "0xC6000039" in e for e in res.errors)
    assert any("Symbolic HVC collision" in e and "ASI_NVVARS_RUNTIME_HVC_ID" in e for e in res.errors)


def test_check_19_catches_collision_in_m1n1_patch(tmp_path: Path) -> None:
    bad_patch = tmp_path / "bad.patch"
    bad_patch.write_text(
        "diff --git a/src/hv/hv_win_bad.h b/src/hv/hv_win_bad.h\n"
        "new file mode 100644\n"
        "--- /dev/null\n"
        "+++ b/src/hv/hv_win_bad.h\n"
        "@@ -0,0 +1,2 @@\n"
        "+#define HV_WIN_HVC_NVRAM 0xC6000039ULL\n"
        "+#define HV_WIN_HVC_UNREG 0xC6000049ULL\n",
        encoding="utf-8",
    )
    res = vs.check_19_hvc_registry_collision_and_parity(
        platform_abi_path=gpa.DEFAULT_SPEC_PATH,
        scan_roots=[],
        m1n1_patch_path=bad_patch,
    )
    assert not res.ok
    assert any("HV_WIN_HVC_NVRAM" in e and "0xC6000039" in e for e in res.errors)
    assert any("0xC6000049" in e for e in res.errors)


# ---------------------------------------------------------------------------
# 4. --m1n1-patch Fallback for Checks 11, 16, 17, 18
# ---------------------------------------------------------------------------

def test_m1n1_patch_fallback_verifies_checks_11_16_17_18() -> None:
    spec = json.loads(vs.SPEC_PATH.read_text(encoding="utf-8"))
    patch_arg = "patches/m1n1/asiwin-el2-hypervisor.patch"

    r11 = vs.check_11_m1n1_xhci_port0_protection(spec, m1n1_patch_override=patch_arg)
    r16 = vs.check_16_acpi_el2_irq_msi_parity(spec, m1n1_patch_override=patch_arg)
    r17 = vs.check_17_s0ix_and_port0_tether_invariants(spec, m1n1_patch_override=patch_arg)
    r18 = vs.check_18_smbios_spb_and_ftpm_hello_contracts(spec, m1n1_patch_override=patch_arg)

    for res in (r11, r16, r17, r18):
        assert res.ok, f"{res.check_id} failed: {res.errors}"
        assert res.warnings == [], f"{res.check_id} unexpectedly warned: {res.warnings}"


def test_m1n1_patch_fallback_catches_port0_regression(tmp_path: Path) -> None:
    spec = json.loads(vs.SPEC_PATH.read_text(encoding="utf-8"))
    bad_patch = tmp_path / "bad_xhci.patch"
    bad_patch.write_text(
        "diff --git a/src/hv/hv_win_xhci.c b/src/hv/hv_win_xhci.c\n"
        "new file mode 100644\n"
        "--- /dev/null\n"
        "+++ b/src/hv/hv_win_xhci.c\n"
        "@@ -0,0 +1,3 @@\n"
        "+void f(void) {\n"
        "+    u32 skip_mask = 0u;\n"
        "+}\n",
        encoding="utf-8",
    )
    r11 = vs.check_11_m1n1_xhci_port0_protection(spec, m1n1_patch_override=str(bad_patch))
    assert not r11.ok
    assert any("forbidden pattern" in e for e in r11.errors)


# ---------------------------------------------------------------------------
# 5. Check 21 UEFI TPM2, Secure Boot & NVRAM Wiring (Positive + Negative)
# ---------------------------------------------------------------------------

def _make_valid_uefi_tree(root: Path) -> Path:
    fw = root / "AsiWinPkg"
    (fw / "Drivers" / "AsiWinTpm2ConfigDxe").mkdir(parents=True)
    (fw / "Drivers" / "AsiWinNvVarsDxe").mkdir(parents=True)

    (fw / "AsiWinPkg.dsc").write_text(
        """[Defines]
  DEFINE SECURE_BOOT_ENABLE = FALSE
  DEFINE TPM2_ENABLE = TRUE

[PcdsFixedAtBuild.common]
!if $(SECURE_BOOT_ENABLE) == TRUE
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxVariableSize|0x10000
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxAuthVariableSize|0x10000
!else
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxVariableSize|0x2000
  gEfiMdeModulePkgTokenSpaceGuid.PcdMaxAuthVariableSize|0x2800
!endif

[Components.common]
  MdeModulePkg/Core/Dxe/DxeMain.inf
  AsiWinPkg/Drivers/AsiWinTpm2ConfigDxe/AsiWinTpm2ConfigDxe.inf
  SecurityPkg/Tcg/Tcg2Dxe/Tcg2Dxe.inf
  SecurityPkg/EnrollFromDefaultKeysApp/EnrollFromDefaultKeysApp.inf
""",
        encoding="utf-8",
    )
    (fw / "AsiWinPkg.fdf").write_text(
        """[FV.FvMain]
  APRIORI DXE {
    INF AsiWinPkg/Drivers/AsiWinTpm2ConfigDxe/AsiWinTpm2ConfigDxe.inf
  }
  INF MdeModulePkg/Core/Dxe/DxeMain.inf
  INF AsiWinPkg/Drivers/AsiWinTpm2ConfigDxe/AsiWinTpm2ConfigDxe.inf
  INF SecurityPkg/Tcg/Tcg2Dxe/Tcg2Dxe.inf
  INF SecurityPkg/EnrollFromDefaultKeysApp/EnrollFromDefaultKeysApp.inf
""",
        encoding="utf-8",
    )
    (fw / "Drivers" / "AsiWinTpm2ConfigDxe" / "AsiWinTpm2ConfigDxe.c").write_text(
        """EFI_STATUS Entry(void) {
  PcdSet64S (PcdTpmBaseAddress, 0x0F4000000ULL);
  PcdSetPtrS (PcdTpmInstanceGuid, &Size, &gEfiTpmDeviceInstanceTpm20DtpmGuid);
  return 0;
}
""",
        encoding="utf-8",
    )
    (fw / "Drivers" / "AsiWinNvVarsDxe" / "AsiWinNvVarsFormat.h").write_text(
        "#define ASI_NVVARS_RUNTIME_HVC_ID 0xC6000040ULL\n",
        encoding="utf-8",
    )
    return fw


def test_check_21_uefi_wiring_positive_and_negative(tmp_path: Path) -> None:
    fw = _make_valid_uefi_tree(tmp_path)
    assert vs.check_21_uefi_tpm2_and_secure_boot_wiring(firmware_root=fw).ok

    # Negative 1: EnrollFromDefaultKeysApp missing from FDF
    fdf_p = fw / "AsiWinPkg.fdf"
    orig_fdf = fdf_p.read_text(encoding="utf-8")
    fdf_p.write_text(
        orig_fdf.replace("  INF SecurityPkg/EnrollFromDefaultKeysApp/EnrollFromDefaultKeysApp.inf\n", ""),
        encoding="utf-8",
    )
    r = vs.check_21_uefi_tpm2_and_secure_boot_wiring(firmware_root=fw)
    assert not r.ok and any("EnrollFromDefaultKeysApp.inf" in e for e in r.errors)
    fdf_p.write_text(orig_fdf, encoding="utf-8")

    # Negative 2: Tcg2Dxe placed before AsiWinTpm2ConfigDxe in APRIORI DXE
    fdf_p.write_text(
        orig_fdf.replace(
            "  APRIORI DXE {\n    INF AsiWinPkg/Drivers/AsiWinTpm2ConfigDxe/AsiWinTpm2ConfigDxe.inf\n  }",
            "  APRIORI DXE {\n    INF SecurityPkg/Tcg/Tcg2Dxe/Tcg2Dxe.inf\n    INF AsiWinPkg/Drivers/AsiWinTpm2ConfigDxe/AsiWinTpm2ConfigDxe.inf\n  }",
        ),
        encoding="utf-8",
    )
    r = vs.check_21_uefi_tpm2_and_secure_boot_wiring(firmware_root=fw)
    assert not r.ok and any("BEFORE" in e for e in r.errors)
    fdf_p.write_text(orig_fdf, encoding="utf-8")

    # Negative 3: PcdMaxAuthVariableSize < 0x10000
    dsc_p = fw / "AsiWinPkg.dsc"
    orig_dsc = dsc_p.read_text(encoding="utf-8")
    dsc_p.write_text(orig_dsc.replace("PcdMaxAuthVariableSize|0x10000", "PcdMaxAuthVariableSize|0x8000"), encoding="utf-8")
    r = vs.check_21_uefi_tpm2_and_secure_boot_wiring(firmware_root=fw)
    assert not r.ok and any("PcdMaxAuthVariableSize" in e for e in r.errors)
    dsc_p.write_text(orig_dsc, encoding="utf-8")

    # Negative 4: ASI_NVVARS_RUNTIME_HVC_ID reverted to 0xC6000039ULL
    nv_p = fw / "Drivers" / "AsiWinNvVarsDxe" / "AsiWinNvVarsFormat.h"
    nv_p.write_text("#define ASI_NVVARS_RUNTIME_HVC_ID 0xC6000039ULL\n", encoding="utf-8")
    r = vs.check_21_uefi_tpm2_and_secure_boot_wiring(firmware_root=fw)
    assert not r.ok and any("0xC6000040" in e for e in r.errors)


# ---------------------------------------------------------------------------
# 6. Check 22 Wave 12 Security & A/B Contracts (Positive + Negative)
# ---------------------------------------------------------------------------

def _make_valid_wave12_repo(root: Path) -> None:
    (root / "specs").mkdir(parents=True)
    shutil.copy2(gpa.DEFAULT_SPEC_PATH, root / "specs" / "platform_abi.json")
    gpa.generate_targets(spec_path=root / "specs" / "platform_abi.json", repo_root=root)

    for mod in ("ans_firewall", "vault", "dma_wx", "ftpm_bitlocker", "nvram_auth", "blackbox_ab"):
        mdir = root / "hypervisor" / "el2_security" / mod
        mdir.mkdir(parents=True, exist_ok=True)
        (mdir / f"hv_win_{mod}.c").write_text(
            f"#include <stdint.h>\nuint64_t hv_win_{mod}_init(void) {{ return 0ULL; }}\n",
            encoding="utf-8",
        )

    (root / "hypervisor" / "pack_boot_bin.py").write_text(
        """MANIFEST_SIZE = 160
FLAG_DISPLAY_PHYSICAL = 1 << 0
FLAG_ED25519_SIG = 1 << 3
FLAG_AB_SLOT_META = 1 << 4
SIG_EXT_MAGIC = b"ASISIG00"
BOOT_PROFILES = {
    "wave11": 0x0000000001cf13bf,
    "wave11_direct_icc": 0x0000000003cf13bf,
    "wave12_gaming_wx": 0x0000000793cf13bf,
}
""",
        encoding="utf-8",
    )


def test_check_22_wave12_security_positive_and_negative(tmp_path: Path) -> None:
    _make_valid_wave12_repo(tmp_path)
    res_ok = vs.check_22_wave12_security_and_ab_contracts(repo_root=tmp_path)
    assert res_ok.ok, res_ok.errors

    # Negative 1: FPU token in EL2 vault module
    vault_c = tmp_path / "hypervisor" / "el2_security" / "vault" / "hv_win_vault.c"
    orig_vault = vault_c.read_text(encoding="utf-8")
    vault_c.write_text(orig_vault + "double bad_fpu = 1.0;\n", encoding="utf-8")
    r = vs.check_22_wave12_security_and_ab_contracts(repo_root=tmp_path)
    assert not r.ok and any("FPU violation" in e for e in r.errors)
    vault_c.write_text(orig_vault, encoding="utf-8")

    # Negative 2: malloc() in EL2 dma_wx module
    dma_c = tmp_path / "hypervisor" / "el2_security" / "dma_wx" / "hv_win_dma_wx.c"
    orig_dma = dma_c.read_text(encoding="utf-8")
    dma_c.write_text(orig_dma + "void *p(void) { return malloc(64); }\n", encoding="utf-8")
    r = vs.check_22_wave12_security_and_ab_contracts(repo_root=tmp_path)
    assert not r.ok and any("heap allocation" in e for e in r.errors)
    dma_c.write_text(orig_dma, encoding="utf-8")

    # Negative 3: high-16 flag bit in pack_boot_bin.py
    pbb = tmp_path / "hypervisor" / "pack_boot_bin.py"
    orig_pbb = pbb.read_text(encoding="utf-8")
    pbb.write_text(orig_pbb + "FLAG_ILLEGAL_HIGH = 1 << 16\n", encoding="utf-8")
    r = vs.check_22_wave12_security_and_ab_contracts(repo_root=tmp_path)
    assert not r.ok and any("low-16-only" in e for e in r.errors)
    pbb.write_text(orig_pbb, encoding="utf-8")


# ---------------------------------------------------------------------------
# 7. Check 23 Wave 13 FEAT_NV2 Coexistence Invariants (Positive + Negative)
# ---------------------------------------------------------------------------

def _make_valid_wave13_repo(root: Path) -> None:
    (root / "specs").mkdir(parents=True)
    shutil.copy2(gpa.DEFAULT_SPEC_PATH, root / "specs" / "platform_abi.json")

    nv2_dir = root / "hypervisor" / "el2_security" / "nv2_nested"
    nv2_dir.mkdir(parents=True)
    (nv2_dir / "hv_win_nv2_nested.c").write_text(
        """#include <stdint.h>
#define NV2_HOST_GRANULE_16K 0x4000U
#define NV2_SUBPAGE_4K       0x1000U
int nv2_vmid_allowed(uint32_t vmid) {
    if (vmid == 0U) return 0;
    return 1;
}
int nv2_subpage_wx_flip(uint64_t ipa) {
    return (int)((ipa & (NV2_HOST_GRANULE_16K - 1U)) / NV2_SUBPAGE_4K);
}
""",
        encoding="utf-8",
    )

    ps_dir = root / "tools" / "wdk_build"
    ps_dir.mkdir(parents=True)
    (ps_dir / "harden_windows_update.ps1").write_text(
        """param(
    [ValidateSet("GamingThinEL2", "SecurityDevNV2")]
    [string]$BootProfile = "GamingThinEL2"
)
# AsiWinBootGuard AsiWinBootGuard.ps1
# EnableVirtualizationBasedSecurity HypervisorEnforcedCodeIntegrity
# AllowUpgradesWithUnsupportedTPMOrCPU hypervisorlaunchtype vsmlaunchtype
""",
        encoding="utf-8",
    )


def test_check_23_wave13_nv2_positive_and_negative(tmp_path: Path) -> None:
    spec = json.loads(vs.SPEC_PATH.read_text(encoding="utf-8"))
    _make_valid_wave13_repo(tmp_path)
    res_ok = vs.check_23_wave13_nv2_coexistence_invariants(spec, repo_root=tmp_path)
    assert res_ok.ok, res_ok.errors

    # Negative 1: remove VMID 0 reservation guard
    nv2_c = tmp_path / "hypervisor" / "el2_security" / "nv2_nested" / "hv_win_nv2_nested.c"
    orig_nv2 = nv2_c.read_text(encoding="utf-8")
    nv2_c.write_text(
        "#define NV2_HOST_GRANULE_16K 0x4000U\n"
        "#define NV2_SUBPAGE_4K 0x1000U\n"
        "int nv2_subpage_wx_flip(void) { return 0; }\n",
        encoding="utf-8",
    )
    r = vs.check_23_wave13_nv2_coexistence_invariants(spec, repo_root=tmp_path)
    assert not r.ok and any("VMID 0" in e for e in r.errors)
    nv2_c.write_text(orig_nv2, encoding="utf-8")

    # Negative 2: default -BootProfile flipped to SecurityDevNV2 (breaks Check 10 safe default)
    ps_p = tmp_path / "tools" / "wdk_build" / "harden_windows_update.ps1"
    orig_ps = ps_p.read_text(encoding="utf-8")
    ps_p.write_text(orig_ps.replace('= "GamingThinEL2"', '= "SecurityDevNV2"'), encoding="utf-8")
    r = vs.check_23_wave13_nv2_coexistence_invariants(spec, repo_root=tmp_path)
    assert not r.ok and any("Check 10 safe default" in e for e in r.errors)
    ps_p.write_text(orig_ps, encoding="utf-8")
