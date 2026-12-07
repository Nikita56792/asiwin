#!/usr/bin/env python3
"""
Three-Tier Verification Harness for Native Windows 11 ARM64 on Apple Silicon.
Inspired by the Wii U port verification pyramid (Host -> Isolated Emulator -> Hardware):
  - Tier 1: Toolchain, static checkers (acpigen, vGIC, ACPI), host unit tests
  - Tier 2: Isolated QEMU runs (QTest GICv3 oracle, QEMU-SPTM AICv1/v2 qtest, Watari EL2 live boot)
  - Artifacts: Structured result.json + logs in /Volumes/w11-dev/runs/<timestamp>/
"""
from __future__ import annotations

import datetime as dt
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

W11_ROOT = Path("/Users/nikitasyzdykov/Desktop/w11")
W11_DEV = Path("/Volumes/w11-dev")
VENV_PY = W11_ROOT / ".venv/bin/python"

ENV = os.environ.copy()
ENV["PATH"] = (
    f"{W11_ROOT / '.venv/bin'}:/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/opt/homebrew/sbin:"
    + ENV.get("PATH", "")
)


def run_step(name: str, cmd: list[str], cwd: Path | None = None, env_extra: dict | None = None, timeout: int = 120) -> dict:
    t0 = time.monotonic()
    run_env = ENV.copy()
    if env_extra:
        run_env.update(env_extra)
    try:
        proc = subprocess.run(
            cmd,
            cwd=str(cwd) if cwd else None,
            env=run_env,
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        ok = proc.returncode == 0
        return {
            "name": name,
            "ok": ok,
            "returncode": proc.returncode,
            "seconds": round(time.monotonic() - t0, 2),
            "stdout_tail": "\n".join(proc.stdout.splitlines()[-15:]),
            "stderr_tail": "\n".join(proc.stderr.splitlines()[-15:]),
        }
    except Exception as exc:
        return {
            "name": name,
            "ok": False,
            "returncode": -1,
            "seconds": round(time.monotonic() - t0, 2),
            "error": str(exc),
        }


def main() -> int:
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_dir = (W11_DEV / "runs" / f"stack-check-{stamp}") if W11_DEV.exists() else (W11_ROOT / "runs" / f"stack-check-{stamp}")
    run_dir.mkdir(parents=True, exist_ok=True)

    required_bins = [
        "clang", "ld.lld", "llvm-objcopy", "iasl", "nasm", "dtc",
        "aarch64-elf-gcc", "aarch64-elf-objdump", "aarch64-elf-gdb",
        "qemu-system-aarch64", "swtpm", "wimlib-imagex", "mcopy", "mkfs.fat", "sgdisk", "rizin",
    ]
    bins_report = {b: shutil.which(b, path=ENV["PATH"]) for b in required_bins}

    emulators = {
        "qemu_stock": Path("/opt/homebrew/bin/qemu-system-aarch64"),
        "qemu_watari": W11_DEV / "qemu/watari-build/qemu-system-aarch64",
        "qemu_sptm": W11_DEV / "qemu/sptm-build/qemu-system-aarch64",
        "qemu_sptm_aic_qtest": W11_DEV / "qemu/sptm-build/tests/qtest/apple-aic-test",
    }
    emu_report = {k: {"path": str(v), "exists": v.exists()} for k, v in emulators.items()}

    checks = []
    # Tier 1: WatariBoot acpigen + EL2 host unit tests
    checks.append(run_step("tier1_watariboot_acpigen", ["make", "test"], cwd=W11_ROOT / "source/WatariBoot-main/tools/acpigen"))
    checks.append(run_step("tier1_watariboot_el2_host", ["make", "test"], cwd=W11_ROOT / "source/WatariBoot-main/el2"))

    # Tier 1: SiliconCamp static checkers
    checks.append(run_step("tier1_siliconcamp_vgic_static", [str(VENV_PY), "scripts/check-vgic.py"], cwd=W11_ROOT / "source/SiliconCamp-main"))
    checks.append(run_step("tier1_siliconcamp_selftest_static", [str(VENV_PY), "scripts/check-vgic-selftest.py"], cwd=W11_ROOT / "source/SiliconCamp-main"))

    # Tier 2A: Stock QEMU GICv3 QTest oracle
    checks.append(run_step("tier2a_qemu_gicv3_oracle", [str(VENV_PY), "scripts/check-gicv3-oracle.py"], cwd=W11_ROOT / "source/SiliconCamp-main"))

    # Tier 2A: Stock QEMU live EL2 boot (WatariBoot)
    checks.append(run_step("tier2a_qemu_el2_boot", ["./run-qemu.sh"], cwd=W11_ROOT / "source/WatariBoot-main/el2/boot"))
    checks.append(run_step("tier2a_qemu_el2_vgic_traps", ["./run-m1.sh"], cwd=W11_ROOT / "source/WatariBoot-main/el2/boot"))

    # Tier 1: Phase 1 & 2 Unified Project Suites (Hardware, Dynamic ACPI, Unified m1n1-win EL2, Drivers, WDK PE32+ Probe)
    checks.append(run_step("phase1_hardware_iodt_validate", [str(VENV_PY), "parse_iodt.py", "--validate"], cwd=W11_ROOT / "hardware"))
    checks.append(run_step("phase1_dynamic_acpi_7_socs", ["make", "test"], cwd=W11_ROOT / "acpi"))
    checks.append(run_step("phase2_unified_m1n1_el2_host", ["make", "test"], cwd=W11_ROOT / "hypervisor/tests"))
    boot_bin = W11_DEV / "images/asiwin-t6041-boot.bin"
    if boot_bin.exists():
        checks.append(run_step("phase2_asiboot0_verify", [str(VENV_PY), "pack_boot_bin.py", "--verify", str(boot_bin)], cwd=W11_ROOT / "hypervisor"))
    checks.append(run_step("phase2_driver_apple_ans", ["make", "test"], cwd=W11_ROOT / "drivers/apple-ans"))
    checks.append(run_step("phase2_driver_apple_input", ["make", "test"], cwd=W11_ROOT / "drivers/apple-input"))
    checks.append(run_step("phase2_driver_apple_agx_2d_3d", ["make", "test"], cwd=W11_ROOT / "drivers/apple-agx"))
    checks.append(run_step("phase3_driver_apple_wlan_bt", ["make", "test"], cwd=W11_ROOT / "drivers/apple-wlan-bt"))
    checks.append(run_step("phase3_driver_apple_audio_dsp", ["make", "test"], cwd=W11_ROOT / "drivers/apple-audio"))
    checks.append(run_step("phase3_driver_apple_power", ["make", "test"], cwd=W11_ROOT / "drivers/apple-power"))
    if (W11_ROOT / "drivers/apple-camera/Makefile").exists():
        checks.append(run_step("phase3_driver_apple_camera", ["make", "test"], cwd=W11_ROOT / "drivers/apple-camera"))
    if (W11_ROOT / "drivers/apple-agx-vk/Makefile").exists():
        checks.append(run_step("phase3_driver_apple_agx_vk", ["make", "test"], cwd=W11_ROOT / "drivers/apple-agx-vk"))
    checks.append(run_step("phase2_wdk_pe32_arm64_probe", ["make", "verify"], cwd=W11_ROOT / "bench/wdk_probe"))
    checks.append(run_step("phase3_macos_pe32_drivers", [str(VENV_PY), "build_drivers_macos.py"], cwd=W11_ROOT / "tools/wdk_build"))
    checks.append(run_step("phase3_whql_dch_audit", [str(VENV_PY), "prepare_whql_submission.py", "--audit"], cwd=W11_ROOT / "tools/wdk_build"))
    if (W11_ROOT / "tools/verify_specs.py").exists():
        checks.append(run_step("phase3_hase_spec_contracts", [str(VENV_PY), "verify_specs.py"], cwd=W11_ROOT / "tools"))
    checks.append(run_step("phase3_wdk_parallels_check", [str(VENV_PY), "build_wdk_parallels.py", "--check"], cwd=W11_ROOT / "tools/wdk_build"))
    checks.append(run_step("phase3_bringup_tether_tests", [str(VENV_PY), "-m", "pytest", "-q", "test_asiwin_tether.py"], cwd=W11_ROOT / "bringup"))
    checks.append(run_step("phase3_bringup_preflight", [str(VENV_PY), "asiwin_tether.py", "preflight"], cwd=W11_ROOT / "bringup"))

    # Tier 2B: Watari QEMU (AICv1 M1 regression + AICv2/v3 M4 Max 1TB RAM QTests + EL2->AsiWinPkg chain)
    if emulators["qemu_watari"].exists():
        checks.append(
            run_step(
                "tier2b_qemu_watari_aic_boot",
                ["./run-m1-6.sh"],
                cwd=W11_ROOT / "source/WatariBoot-main/el2/boot",
                env_extra={"QEMU": str(emulators["qemu_watari"])},
            )
        )
        checks.append(
            run_step(
                "phase1_qemu_m4max_aic3_1tb",
                [str(VENV_PY), "test_m4_qemu.py"],
                cwd=W11_ROOT / "patches/qemu",
            )
        )
        checks.append(
            run_step(
                "phase2_el2_chain_t6041_highram",
                [str(VENV_PY), "w11_bench.py", "el2-chain", "--el2-mode", "watari-aic", "--label", "ci-el2-chain"],
                cwd=W11_ROOT / "bench",
            )
        )

    # Tier 2B: Native EDK2 AsiWinPkg 16-core live QEMU EL2 -> Dynamic ACPI -> vGIC 53/53 -> Win11 bootmgfw.efi
    asiwin_fd = W11_DEV / "edk2/out/ASI_WIN_EFI-qemu_virt-pl011.fd"
    if not asiwin_fd.exists():
        asiwin_fd = W11_ROOT / "firmware/build/ASI_WIN_EFI.fd"
    winram_img = W11_DEV / "images/winram.img"
    if asiwin_fd.exists() and winram_img.exists():
        checks.append(
            run_step(
                "phase2_edk2_16c_acpi_vgic_win11",
                [
                    str(VENV_PY),
                    str(W11_ROOT / "tools/launch_w11_qemu.py"),
                    "--mode", "tcg-el2",
                    "--smp", "16",
                    "--memory", "2G",
                    "--kernel", str(asiwin_fd),
                    "--disk", str(winram_img),
                    "--marker", "[ASIWIN-ACPI] Installed MADT, PPTT",
                    "--marker", "[VGIC-SELFTEST] PASS",
                    "--marker", "cores=16",
                    "--marker", "Loading files...",
                    "--timeout", "30",
                    "--label", "ci-asiwin-16c-win11",
                ],
                cwd=W11_ROOT,
            )
        )

    # Tier 2B: QEMU-SPTM AICv1/AICv2 qtest if built
    if emulators["qemu_sptm"].exists() and emulators["qemu_sptm_aic_qtest"].exists():
        checks.append(
            run_step(
                "tier2b_qemu_sptm_aic_v1_v2_qtest",
                [str(emulators["qemu_sptm_aic_qtest"])],
                env_extra={"QTEST_QEMU_BINARY": str(emulators["qemu_sptm"])},
            )
        )

    summary = {
        "timestamp": stamp,
        "workspace_apfs_mounted": W11_DEV.exists(),
        "binaries": bins_report,
        "emulators": emu_report,
        "checks": checks,
        "all_passed": all(bins_report.values()) and all(c["ok"] for c in checks),
    }
    out_file = run_dir / "result.json"
    out_file.write_text(json.dumps(summary, indent=2))

    print(f"Run artifact: {out_file}")
    missing_bins = [k for k, v in bins_report.items() if not v]
    print(f"CLI tools: {len(bins_report) - len(missing_bins)}/{len(bins_report)} present" + (f" (missing: {missing_bins})" if missing_bins else ""))
    for k, v in emu_report.items():
        print(f"Emulator {k:20s}: {'READY' if v['exists'] else 'MISSING'} ({v['path']})")
    for c in checks:
        status = "PASS" if c["ok"] else "FAIL"
        print(f"[{status}] {c['name']:36s} ({c['seconds']}s)")
    return 0 if summary["all_passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
