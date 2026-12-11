#!/usr/bin/env python3
"""Unit tests for Windows 11 3rd Apple Silicon Startup Options provisioning tool & icon."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import plistlib
import stat
import struct
import subprocess
import sys

import pytest

BOOT_ENTRY_DIR = Path(__file__).resolve().parent
REPO_ROOT = BOOT_ENTRY_DIR.parent.parent
if str(BOOT_ENTRY_DIR) not in sys.path:
    sys.path.insert(0, str(BOOT_ENTRY_DIR))
if str(REPO_ROOT / "hypervisor") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "hypervisor"))

import generate_win11_icon as icon_mod
import pack_boot_bin
import setup_win11_boot_entry as mod


def _make_synthetic_asiboot0(
    tmp_path: Path,
    *,
    soc: str = "t8112",
    win_flags: int = 0x001F07FF,
    include_stackbot: bool = True,
    include_arm64_magic: bool = True,
) -> Path:
    """Create a valid minimal synthetic ASIBOOT0 image for fast hermetic tests."""
    # Minimal 64 KiB m1n1-raw stub with ARM64 NOP at 0x800 and STACKBOT at end.
    m1n1 = bytearray(0x10000)
    # ARM64 `mov x19, x0` (0xaa0003f3) at offset 0x800 (_start)
    m1n1[0x800:0x804] = bytes.fromhex("f30300aa")
    if include_stackbot:
        m1n1[-8:] = b"STACKBOT"

    # Minimal 4 KiB UEFI FD with ARM64 Image magic 'ARM\x64' at +0x38.
    uefi = bytearray(0x1000)
    if include_arm64_magic:
        uefi[0x38:0x3C] = b"ARM\x64"

    img_bytes, _manifest = pack_boot_bin.pack_boot_image(
        bytes(m1n1),
        bytes(uefi),
        soc=soc,
        win_flags=win_flags,
    )
    out = tmp_path / f"asiwin-{soc}-synthetic.bin"
    out.write_bytes(img_bytes)
    return out


# ---------------------------------------------------------------------------
# 1. Windows 11 .VolumeIcon.icns Asset & Generator Tests
# ---------------------------------------------------------------------------


def test_prebuilt_windows11_icns_is_valid_and_has_retina_chunks() -> None:
    icns_path = BOOT_ENTRY_DIR / "Windows11VolumeIcon.icns"
    assert icns_path.is_file(), f"Missing prebuilt icon at {icns_path}"
    res = icon_mod.verify_icns(icns_path)
    assert res.file_size > 10_000
    assert res.png_chunk_count >= 5
    for required in (b"ic08", b"ic09", b"ic10"):
        assert required in res.chunk_types


def test_icon_generator_produces_valid_4pane_fluent_logo(tmp_path: Path) -> None:
    out_icns = tmp_path / "TestWin11.icns"
    out_png = tmp_path / "TestWin11.png"
    res = icon_mod.generate_icns(out_icns, preview_png=out_png)
    assert res.file_size > 10_000
    assert out_png.is_file()

    from PIL import Image

    im = Image.open(out_png)
    assert im.size == (1024, 1024)
    assert im.mode == "RGBA"

    # Center cross-gap and outer corners must be fully transparent.
    assert im.getpixel((512, 512))[3] == 0
    assert im.getpixel((10, 10))[3] == 0
    assert im.getpixel((1013, 1013))[3] == 0

    # All 4 Windows panes must be opaque blue (B > R).
    for cx, cy in ((300, 300), (724, 300), (300, 724), (724, 724)):
        r, g, b, a = im.getpixel((cx, cy))
        assert a == 255
        assert b > r and b >= 180


def test_icon_verifier_rejects_corrupted_icns(tmp_path: Path) -> None:
    bad_magic = tmp_path / "bad_magic.icns"
    bad_magic.write_bytes(b"NOPE" + struct.pack(">I", 16) + b"\x00" * 8)
    with pytest.raises(ValueError, match="Invalid ICNS magic"):
        icon_mod.verify_icns(bad_magic)

    bad_len = tmp_path / "bad_len.icns"
    bad_len.write_bytes(b"icns" + struct.pack(">I", 9999) + b"\x00" * 16)
    with pytest.raises(ValueError, match="declared length"):
        icon_mod.verify_icns(bad_len)

    missing_retina = tmp_path / "tiny.icns"
    png_stub = b"\x89PNG\r\n\x1a\n" + b"\x00" * 16
    chunk = struct.pack(">4sI", b"icp4", 8 + len(png_stub)) + png_stub
    missing_retina.write_bytes(struct.pack(">4sI", b"icns", 8 + len(chunk)) + chunk)
    with pytest.raises(ValueError, match="missing required high-res chunks"):
        icon_mod.verify_icns(missing_retina)


# ---------------------------------------------------------------------------
# 2. Partition Safety Guards (Exact M2 disk0s1..disk0s8 Protection)
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    "protected_dev",
    ["disk0s1", "disk0s2", "disk0s3", "disk0s4", "disk0s5", "disk0s6", "disk0s8"],
)
def test_safety_refuses_all_protected_m2_partitions(protected_dev: str) -> None:
    snap = mod.m2_reference_snapshot()
    with pytest.raises(mod.SafetyError, match="SAFETY REFUSAL"):
        mod.plan_disk_action(snap, target_partition=protected_dev)


def test_safety_refuses_m1n1_dev_and_esp_even_if_renumbered() -> None:
    base = mod.m2_reference_snapshot()
    shifted_m1n1_stub = mod.PartitionRecord(
        "disk0s9",
        "Apple_APFS",
        250_000_000_000,
        2_684_354_560,
        volume_names=("m1n1-dev",),
        container_ref="disk9",
        vgid="SOME-OTHER-VGID",
        has_custom_boot_policy=True,
    )
    shifted_esp = mod.PartitionRecord(
        "disk0s10",
        "Microsoft Basic Data",
        253_000_000_000,
        500_000_000,
        gpt_uuid=mod.M1N1_DEV_ESP_GUID,
        volume_names=("SomeOtherLabel",),
    )
    snap = mod.DiskSnapshot(
        system_disk=base.system_disk,
        total_size=base.total_size,
        partitions=base.partitions + (shifted_m1n1_stub, shifted_esp),
        booted_macos_vgid=base.booted_macos_vgid,
        donor_stub_partition="disk0s9",
        donor_stub_vgid="SOME-OTHER-VGID",
    )

    with pytest.raises(mod.SafetyError, match="SAFETY REFUSAL"):
        mod.plan_disk_action(snap, target_partition="disk0s9")
    with pytest.raises(mod.SafetyError, match="SAFETY REFUSAL"):
        mod.plan_disk_action(snap, target_partition="disk0s10")


def test_safety_refuses_kmutil_against_protected_targets() -> None:
    snap = mod.m2_reference_snapshot()
    for bad_mount in (
        "/",
        "/Volumes/Macintosh HD",
        "/Volumes/m1n1-dev",
        "/Volumes/WIN11",
        "/Volumes/WINESP",
        "/tmp/not_volumes",
    ):
        with pytest.raises(mod.SafetyError, match="SAFETY REFUSAL"):
            mod.assert_safe_kmutil_target(bad_mount, "11111111-2222-3333-4444-555555555555", snap)

    with pytest.raises(mod.SafetyError, match="booted macOS VGID"):
        mod.assert_safe_kmutil_target("/Volumes/Windows 11", snap.booted_macos_vgid, snap)

    with pytest.raises(mod.SafetyError, match="m1n1-dev donor VGID"):
        mod.assert_safe_kmutil_target("/Volumes/Windows 11", snap.donor_stub_vgid, snap)

    # Valid isolated Windows 11 stub passes cleanly.
    mod.assert_safe_kmutil_target("/Volumes/Windows 11", "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE", snap)


def test_plan_blocks_macos_shrink_without_explicit_opt_in() -> None:
    snap = mod.m2_reference_snapshot()
    plan = mod.plan_disk_action(snap, allow_shrink_macos=False)
    assert plan.strategy == "blocked"
    assert "--allow-shrink-macos" in plan.block_reason
    assert plan.commands_preview == ()


def test_plan_allows_safe_macos_shrink_when_opted_in_with_enough_free_space() -> None:
    snap = mod.m2_reference_snapshot()
    plan = mod.plan_disk_action(snap, allow_shrink_macos=True)
    assert plan.strategy == "shrink_macos"
    assert plan.macos_shrink_partition == "disk0s2"
    assert plan.after_partition == "disk0s2"
    assert plan.macos_remaining_free_bytes >= mod.MIN_MACOS_FREE_RESERVE_BYTES
    assert plan.donor_stub_partition == "disk0s4"
    assert any("resizeContainer disk0s2" in c for c in plan.commands_preview)
    assert any("addPartition disk0s2 apfs 'Windows 11'" in c for c in plan.commands_preview)


def test_plan_refuses_macos_shrink_when_below_25gib_free_reserve() -> None:
    base = mod.m2_reference_snapshot()
    tight_parts = []
    for p in base.partitions:
        if p.identifier == "disk0s2":
            tight_parts.append(
                mod.PartitionRecord(
                    identifier=p.identifier,
                    content=p.content,
                    offset=p.offset,
                    size=p.size,
                    volume_names=p.volume_names,
                    container_ref=p.container_ref,
                    capacity_ceiling=p.capacity_ceiling,
                    capacity_free=20 * 1024 ** 3,  # Only 20 GiB free -> shrinking violates 25 GiB reserve!
                    min_resize_preferred=150_000_000_000,
                    vgid=p.vgid,
                    is_booted_macos=True,
                    is_full_macos=True,
                )
            )
        else:
            tight_parts.append(p)
    snap = mod.DiskSnapshot(
        system_disk=base.system_disk,
        total_size=base.total_size,
        partitions=tuple(tight_parts),
        booted_macos_vgid=base.booted_macos_vgid,
        donor_stub_partition=base.donor_stub_partition,
        donor_stub_vgid=base.donor_stub_vgid,
    )
    with pytest.raises(mod.SafetyError, match="minimum safe reserve"):
        mod.plan_disk_action(snap, allow_shrink_macos=True)


def test_plan_prefers_existing_free_space_without_touching_macos() -> None:
    base = mod.m2_reference_snapshot()
    free_gap = mod.PartitionRecord(
        identifier="",
        content="FREE",
        offset=237_367_212_576,
        size=4 * 1024 ** 3,
        free=True,
        prev_identifier="disk0s6",
    )
    snap = mod.DiskSnapshot(
        system_disk=base.system_disk,
        total_size=base.total_size,
        partitions=base.partitions[:6] + (free_gap,) + base.partitions[7:],
        booted_macos_vgid=base.booted_macos_vgid,
        donor_stub_partition=base.donor_stub_partition,
        donor_stub_vgid=base.donor_stub_vgid,
    )
    plan = mod.plan_disk_action(snap, allow_shrink_macos=True)
    assert plan.strategy == "use_free_space"
    assert plan.after_partition == "disk0s6"
    assert plan.macos_shrink_partition == ""
    assert not any("resizeContainer" in c for c in plan.commands_preview)


def test_plan_allows_clean_empty_target_apfs_partition() -> None:
    base = mod.m2_reference_snapshot()
    empty_apfs = mod.PartitionRecord(
        identifier="disk0s9",
        content="Apple_APFS",
        offset=240_000_000_000,
        size=2_684_354_560,
        volume_names=("Untitled",),
        container_ref="disk9",
    )
    snap = mod.DiskSnapshot(
        system_disk=base.system_disk,
        total_size=base.total_size,
        partitions=base.partitions + (empty_apfs,),
        booted_macos_vgid=base.booted_macos_vgid,
        donor_stub_partition=base.donor_stub_partition,
        donor_stub_vgid=base.donor_stub_vgid,
    )
    plan = mod.plan_disk_action(snap, target_partition="disk0s9")
    assert plan.strategy == "use_existing_apfs"
    assert plan.target_partition == "disk0s9"


def test_plan_rejects_non_apple_silicon_disk() -> None:
    bad_snap = mod.DiskSnapshot(
        system_disk="disk2",
        total_size=100_000_000_000,
        partitions=(
            mod.PartitionRecord("disk2s1", "EFI", 20_480, 200_000_000),
            mod.PartitionRecord("disk2s2", "Apple_APFS", 200_020_480, 90_000_000_000),
        ),
    )
    with pytest.raises(mod.SafetyError, match="Apple_APFS_ISC"):
        mod.plan_disk_action(bad_snap)


# ---------------------------------------------------------------------------
# 3. ASIBOOT0 / m1n1 Payload Verification & Chainload Safety Tests
# ---------------------------------------------------------------------------


def test_verify_synthetic_asiboot0_and_reject_corruptions(tmp_path: Path) -> None:
    good = _make_synthetic_asiboot0(tmp_path)
    report = mod.verify_asiboot0_image(good, expected_soc="t8112")
    assert report.soc_name == "t8112"
    assert report.chip_id == 0x8112
    assert report.explicit_win_flags in (0x001F07FF, 0x00CE13EF)
    assert report.manifest_offset == 0x10000
    assert report.entry_point_offset == 2048

    # Wrong expected SoC rejected
    with pytest.raises(mod.PayloadError, match="SoC mismatch"):
        mod.verify_asiboot0_image(good, expected_soc="t6041")

    # Corrupted header byte rejected by CRC32
    corrupt = tmp_path / "corrupt.bin"
    raw = bytearray(good.read_bytes())
    raw[0x10010] ^= 0xFF
    corrupt.write_bytes(bytes(raw))
    with pytest.raises(mod.PayloadError, match="ASIBOOT0 verification failed"):
        mod.verify_asiboot0_image(corrupt, expected_soc="t8112")

    # Missing STACKBOT marker rejected
    (tmp_path / "nosb").mkdir()
    no_sb = _make_synthetic_asiboot0(tmp_path / "nosb", include_stackbot=False)
    with pytest.raises(mod.PayloadError, match="STACKBOT"):
        mod.verify_asiboot0_image(no_sb, expected_soc="t8112")

    # Missing ARM64 UEFI magic rejected
    (tmp_path / "noarm").mkdir()
    no_arm = _make_synthetic_asiboot0(tmp_path / "noarm", include_arm64_magic=False)
    with pytest.raises(mod.PayloadError, match="ARM64 Image magic"):
        mod.verify_asiboot0_image(no_arm, expected_soc="t8112")

    # Device path strictly rejected
    with pytest.raises(mod.SafetyError, match="device path"):
        mod.verify_asiboot0_image(Path("/dev/null"))


def test_verify_real_wave29_asiwin_t8112_boot_bin_if_present() -> None:
    real_bin = Path("/Volumes/w11-dev/images/asiwin-t8112-boot.bin")
    if not real_bin.is_file():
        pytest.skip("Wave 29 real asiwin-t8112-boot.bin not mounted on this host")
    report = mod.verify_asiboot0_image(real_bin, expected_soc="t8112")
    assert report.soc_name == "t8112"
    assert report.chip_id == 0x8112
    assert report.manifest_offset >= 0x540000 and (report.manifest_offset % 0x4000) == 0
    assert report.explicit_win_flags in (0x001F07FF, 0x00CE13EF)
    assert report.has_mtp_fw is True
    assert report.size_bytes < mod.MAX_BOOT_BIN_BYTES


def test_chainload_stage1_builder_rejects_m1n1_dev_esp_and_replaces_vars() -> None:
    donor_stage1 = (
        b"\x00" * 0x100
        + b"STACKBOT"
        + f"chosen.asahi,efi-system-partition={mod.M1N1_DEV_ESP_GUID}\n".encode("ascii")
        + f"chainload={mod.M1N1_DEV_ESP_GUID};m1n1/boot.bin\n\x00\x00\x00\x00".encode("ascii")
    )

    # Must strictly refuse binding to m1n1-dev's ESP GUID!
    with pytest.raises(mod.SafetyError, match="SAFETY REFUSAL"):
        mod.build_chainload_stage1(donor_stage1, mod.M1N1_DEV_ESP_GUID)

    # Dedicated WINESP GUID succeeds and strips old m1n1-dev GUID completely!
    winesp_guid = "12345678-9abc-def0-1234-56789abcdef0"
    built = mod.build_chainload_stage1(donor_stage1, winesp_guid.upper())
    assert mod.M1N1_DEV_ESP_GUID.encode("ascii") not in built
    assert f"chosen.asahi,efi-system-partition={winesp_guid}\n".encode("ascii") in built
    assert f"chainload={winesp_guid};m1n1/boot.bin\n\x00\x00\x00\x00".encode("ascii") in built


# ---------------------------------------------------------------------------
# 4. Dry-Run CLI, Staged Stub Tree & POSIX sh -n Syntax Verification
# ---------------------------------------------------------------------------


def test_cli_dry_run_and_stage_dir_end_to_end(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    boot_bin = _make_synthetic_asiboot0(tmp_path)
    stage_dir = tmp_path / "staged_win11"

    rc = mod.main(
        [
            "--dry-run",
            "--use-m2-reference",
            "--allow-shrink-macos",
            "--boot-bin",
            str(boot_bin),
            "--icon",
            str(BOOT_ENTRY_DIR / "Windows11VolumeIcon.icns"),
            "--stage-dir",
            str(stage_dir),
            "--json",
        ]
    )
    assert rc == 0
    payload = json.loads(capsys.readouterr().out)

    assert payload["mode"] == "dry-run"
    assert payload["boot_mode"] == "direct"
    assert payload["stub_label"] == "Windows 11"
    assert payload["plan"]["strategy"] == "shrink_macos"
    assert payload["plan"]["donor_stub_partition"] == "disk0s4"
    assert mod.FINDER_INFO_CUSTOM_ICON_HEX in payload["icon_activation"]["xattr_cmd"]
    assert payload["icon_activation"]["fsctl_bootable_ioctl"] == hex(mod.APFSIOC_VOL_BOOTABLE)
    assert (
        "kmutil configure-boot -c boot.bin --raw --entry-point 2048 --lowest-virtual-address 0"
        in payload["kmutil_1tr_cmd"]
    )

    # Verify staged files
    icon_dst = stage_dir / ".VolumeIcon.icns"
    assert icon_mod.verify_icns(icon_dst).png_chunk_count >= 5

    info_plist = plistlib.loads((stage_dir / "Finish Installation.app/Contents/Info.plist").read_bytes())
    assert info_plist["CFBundleExecutable"] == "step2_launcher.sh"

    iapm = plistlib.loads((stage_dir / "IAPhysicalMedia-disabled.plist").read_bytes())
    assert iapm["AppName"] == "Finish Installation.app"

    step2_path = stage_dir / "Finish Installation.app/Contents/Resources/step2.sh"
    launcher_path = stage_dir / "Finish Installation.app/Contents/MacOS/step2_launcher.sh"
    root_wrapper = stage_dir / "step2.sh"

    for script in (step2_path, launcher_path, root_wrapper):
        assert script.is_file()
        assert (script.stat().st_mode & stat.S_IXUSR) != 0
        # Verify POSIX /bin/sh syntax cleanly with `sh -n`.
        subprocess.run(["/bin/sh", "-n", str(script)], check=True)

    step2_text = step2_path.read_text(encoding="utf-8")
    assert "bputil -d -v" in step2_text
    assert ": Paired" in step2_text
    assert "one true recoveryOS" in step2_text
    assert "bputil -nc -v" in step2_text
    assert "kmutil configure-boot -c \"$boot_bin\" --raw --entry-point 2048 --lowest-virtual-address 0" in step2_text
    assert "/Volumes/Macintosh HD" in step2_text
    assert "/Volumes/m1n1-dev" in step2_text
    assert 'actual_md5="$(md5 -q "$boot_bin")"' in step2_text
    assert hashlib.md5(boot_bin.read_bytes()).hexdigest() in step2_text

    # macOS 26+/27+ 1TR safety: ZERO sha256/shasum/readlink/diff/cmp/awk in any 1TR script
    for script in (step2_path, launcher_path, root_wrapper):
        text = script.read_text(encoding="utf-8")
        for banned_1tr in ("sha256", "shasum", "readlink", "diff", "cmp", "awk"):
            assert banned_1tr not in text.lower(), f"Banned 1TR token {banned_1tr!r} in {script.name}"


def test_macos26_tahoe_hollow_stub_safety_checks(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    # macOS 15 Sequoia allows stub creation
    info_15 = mod.evaluate_macos_stub_safety("15.4", is_apply=True, strategy="use_free_space")
    assert info_15["macos_major"] == 15
    assert info_15["is_tahoe_or_newer"] is False
    assert info_15["hollow_stub_allowed"] is True

    # macOS 26+ (Tahoe) / 27+ refuses hollow stub creation on --apply
    for ver in ("26.0", "26.1.1", "27.0"):
        dry = mod.evaluate_macos_stub_safety(ver, is_apply=False, strategy="shrink_macos")
        assert dry["is_tahoe_or_newer"] is True
        assert dry["hollow_stub_allowed"] is False
        assert dry["warnings"]
        assert "bsd_init: rootvp not authenticated" in dry["warnings"][0]

        with pytest.raises(mod.SafetyError, match="bsd_init: rootvp not authenticated"):
            mod.evaluate_macos_stub_safety(ver, is_apply=True, strategy="shrink_macos")
        with pytest.raises(mod.SafetyError, match="real minimal 2nd macOS volume group"):
            mod.evaluate_macos_stub_safety(ver, is_apply=True, strategy="use_free_space")
        with pytest.raises(mod.SafetyError, match="SAFETY REFUSAL"):
            mod.evaluate_macos_stub_safety(
                ver, is_apply=True, strategy="use_existing_apfs", confirm_real_macos_vg=False
            )

        # Only an explicit existing real minimal 2nd macOS VG with --confirm-real-macos-vg is permitted
        ok = mod.evaluate_macos_stub_safety(
            ver, is_apply=True, strategy="use_existing_apfs", confirm_real_macos_vg=True
        )
        assert ok["is_tahoe_or_newer"] is True

    # Dry-run CLI with --macos-version 26.1 emits warning + macos_compatibility metadata
    boot_bin = _make_synthetic_asiboot0(tmp_path, soc="t6041")
    rc = mod.main(
        [
            "--dry-run",
            "--use-m2-reference",
            "--soc",
            "t6041",
            "--macos-version",
            "26.1",
            "--boot-bin",
            str(boot_bin),
            "--icon",
            str(BOOT_ENTRY_DIR / "Windows11VolumeIcon.icns"),
            "--json",
        ]
    )
    assert rc == 0
    payload = json.loads(capsys.readouterr().out)
    assert payload["macos_compatibility"]["is_tahoe_or_newer"] is True
    assert payload["macos_compatibility"]["hollow_stub_allowed"] is False
    assert any("bsd_init: rootvp not authenticated" in w for w in payload["plan"]["warnings"])


# ---------------------------------------------------------------------------
# 5. M4 (T8132 / T6040 / T6041) & Donor-less macOS 26+ Real 2nd VG Tests
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("soc", "expected_chip_id"),
    [
        ("t8112", 0x8112),
        ("t8132", 0x8132),
        ("t6040", 0x6040),
        ("t6041", 0x6041),
    ],
)
def test_multi_soc_asiboot0_verification_and_default_candidates(
    tmp_path: Path,
    soc: str,
    expected_chip_id: int,
) -> None:
    boot_bin = _make_synthetic_asiboot0(tmp_path, soc=soc)
    report = mod.verify_asiboot0_image(boot_bin, expected_soc=soc)
    assert report.soc_name == soc
    assert report.chip_id == expected_chip_id

    cands = mod.default_boot_bin_candidates(soc)
    assert any(p.name == f"asiwin-{soc}-boot.bin" for p in cands)
    if soc in ("t8132", "t6040", "t6041"):
        assert any("m4-stage" in str(p) for p in cands)


def test_m4_disk_strictly_protects_macos_efi_win11_winesp_and_m1n1_dev_even_with_confirm_vg() -> None:
    base = mod.m4_reference_snapshot()
    # Add an extra EFI + m1n1-dev pair to prove UUID/label/type guards always hold on M4 too
    extra_m1n1 = mod.PartitionRecord(
        "disk0s7",
        "Apple_APFS",
        910_000_000_000,
        2_684_354_560,
        volume_names=("m1n1-dev",),
        container_ref="disk7",
        vgid="M1N1-DEV-VGID-ON-M4",
        has_custom_boot_policy=True,
    )
    extra_esp = mod.PartitionRecord(
        "disk0s8",
        "EFI",
        913_000_000_000,
        500_000_000,
        gpt_uuid=mod.M1N1_DEV_ESP_GUID,
        volume_names=("EFI - M1N1-",),
    )
    snap = mod.DiskSnapshot(
        system_disk=base.system_disk,
        total_size=base.total_size,
        partitions=base.partitions + (extra_m1n1, extra_esp),
        booted_macos_vgid=base.booted_macos_vgid,
        donor_stub_partition="",
        donor_stub_vgid="",
    )

    # Every protected partition must be refused EVEN when --confirm-real-macos-vg is set!
    for protected_dev in ("disk0s1", "disk0s2", "disk0s3", "disk0s5", "disk0s6", "disk0s7", "disk0s8"):
        with pytest.raises(mod.SafetyError, match="SAFETY REFUSAL"):
            mod.plan_disk_action(
                snap,
                target_partition=protected_dev,
                strategy="use_existing_apfs",
                confirm_real_macos_vg=True,
            )

    # And disk0s4 (real minimal 2nd macOS VG) must STILL be refused WITHOUT --confirm-real-macos-vg
    with pytest.raises(mod.SafetyError, match="full macOS installation"):
        mod.plan_disk_action(
            snap,
            target_partition="disk0s4",
            strategy="use_existing_apfs",
            confirm_real_macos_vg=False,
        )

    # With --strategy use_existing_apfs --confirm-real-macos-vg, disk0s4 is accepted cleanly!
    plan = mod.plan_disk_action(
        snap,
        target_partition="disk0s4",
        strategy="use_existing_apfs",
        confirm_real_macos_vg=True,
    )
    assert plan.strategy == "use_existing_apfs"
    assert plan.target_partition == "disk0s4"
    assert plan.donor_stub_partition == ""
    assert not any("changeVolumeRole" in c for c in plan.commands_preview)


def test_m4_donorless_live_apply_real_2nd_macos_vg_on_macos26(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    snap = mod.m4_reference_snapshot()
    boot_bin = _make_synthetic_asiboot0(tmp_path, soc="t6041")
    boot_bytes = boot_bin.read_bytes()
    boot_sha256 = hashlib.sha256(boot_bytes).hexdigest()
    boot_md5 = hashlib.md5(boot_bytes).hexdigest()
    icon_path = BOOT_ENTRY_DIR / "Windows11VolumeIcon.icns"

    # Simulated mount root of the real minimal 2nd macOS VG (must stay under /Volumes/ prefix for assert_safe_kmutil_target)
    fake_sys_mount = tmp_path / "Volumes" / "AsiWinMacOS"
    sealed_cs = fake_sys_mount / "System" / "Library" / "CoreServices"
    sealed_cs.mkdir(parents=True, exist_ok=True)
    sealed_sysver = sealed_cs / "SystemVersion.plist"
    sealed_sysver.write_bytes(plistlib.dumps({"ProductVersion": "26.2", "ProductBuildVersion": "26C100"}))

    plan = mod.plan_disk_action(
        snap,
        stub_label="Windows 11",
        target_partition="disk0s4",
        strategy="use_existing_apfs",
        confirm_real_macos_vg=True,
    )
    assert plan.donor_stub_partition == ""

    recorded_cmds: list[list[str]] = []
    icon_flag_mounts: list[Path] = []
    donor_clone_called = False

    def fake_resolve(ctref: str) -> dict[str, object]:
        assert ctref == "disk6"
        return {
            "container": {"ContainerReference": "disk6"},
            "vgid": "M4-WIN11-2ND-MACOS-VGID",
            "by_role": {
                "System": {"DeviceIdentifier": "disk6s1", "APFSVolumeUUID": "SYS-UUID-M4"},
                "Data": {"DeviceIdentifier": "disk6s5", "APFSVolumeUUID": "DATA-UUID-M4"},
                "Preboot": {"DeviceIdentifier": "disk6s2", "APFSVolumeUUID": "PB-UUID-M4"},
                "Recovery": {"DeviceIdentifier": "disk6s3", "APFSVolumeUUID": "REC-UUID-M4"},
            },
        }

    def fake_mount(dev_id: str, *, read_only: bool = False) -> Path:
        assert dev_id == "disk6s1"
        assert not read_only
        return fake_sys_mount

    def fake_clone(**_kwargs: object) -> None:
        nonlocal donor_clone_called
        donor_clone_called = True
        raise AssertionError("_clone_donor_apple_stub_files must NEVER run on real 2nd macOS VG")

    def fake_apply_icon(mount: Path) -> None:
        icon_flag_mounts.append(mount)

    def fake_subproc_run(cmd: list[str], **_kwargs: object) -> subprocess.CompletedProcess[str]:
        recorded_cmds.append(list(cmd))
        return subprocess.CompletedProcess(cmd, 0, "", "")

    monkeypatch.setattr(mod.sys, "platform", "darwin")
    monkeypatch.setattr(mod.os, "geteuid", lambda: 0)
    monkeypatch.setattr(mod, "_resolve_container_volumes", fake_resolve)
    monkeypatch.setattr(mod, "_mount_volume", fake_mount)
    monkeypatch.setattr(mod, "_clone_donor_apple_stub_files", fake_clone)
    monkeypatch.setattr(mod, "apply_custom_volume_icon_flags", fake_apply_icon)
    monkeypatch.setattr(mod, "assert_safe_kmutil_target", lambda m, v, s: None)
    monkeypatch.setattr(mod.subprocess, "run", fake_subproc_run)

    res = mod.execute_live_apply(
        snapshot=snap,
        plan=plan,
        boot_bytes=boot_bytes,
        boot_sha256=boot_sha256,
        boot_md5=boot_md5,
        icon_path=icon_path,
        boot_mode="direct",
        admin_user="admin",
        keep_macos_default=True,
        macos_version="26.2",
        confirm_real_macos_vg=True,
    )

    assert res["mode"] == "real_2nd_macos_vg"
    assert res["stub_partition"] == "disk0s4"
    assert res["vgid"] == "M4-WIN11-2ND-MACOS-VGID"
    assert not donor_clone_called
    assert icon_flag_mounts == [fake_sys_mount]

    # Sealed Apple SystemVersion.plist MUST remain untouched; NO .IAPhysicalMedia overwrite!
    assert sealed_sysver.is_file()
    assert not (sealed_cs / "SystemVersion-disabled.plist").exists()
    assert not (fake_sys_mount / ".IAPhysicalMedia").exists()

    # No APFS role mutation commands, only bless --setBoot on /dev/disk6s1
    assert any(cmd[:3] == ["/usr/sbin/bless", "--setBoot", "--device"] and "/dev/disk6s1" in cmd for cmd in recorded_cmds)
    assert not any("changeVolumeRole" in " ".join(cmd) or "addVolume" in " ".join(cmd) for cmd in recorded_cmds)

    # Staged files verified on real 2nd macOS VG mount
    step2 = fake_sys_mount / "Finish Installation.app" / "Contents" / "Resources" / "step2.sh"
    assert step2.is_file()
    assert (fake_sys_mount / ".VolumeIcon.icns").is_file()
    assert (fake_sys_mount / "step2.sh").is_file()
    step2_text = step2.read_text(encoding="utf-8")
    assert boot_md5 in step2_text
    assert "M4-WIN11-2ND-MACOS-VGID" in step2_text


def test_m4_cli_dry_run_with_use_m4_reference(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
) -> None:
    boot_bin = _make_synthetic_asiboot0(tmp_path, soc="t8132")
    rc = mod.main(
        [
            "--dry-run",
            "--use-m4-reference",
            "--soc",
            "t8132",
            "--strategy",
            "use_existing_apfs",
            "--target-partition",
            "disk0s4",
            "--confirm-real-macos-vg",
            "--macos-version",
            "26.2",
            "--boot-bin",
            str(boot_bin),
            "--icon",
            str(BOOT_ENTRY_DIR / "Windows11VolumeIcon.icns"),
            "--json",
        ]
    )
    assert rc == 0
    payload = json.loads(capsys.readouterr().out)
    assert payload["plan"]["strategy"] == "use_existing_apfs"
    assert payload["plan"]["target_partition"] == "disk0s4"
    assert payload["plan"]["donor_stub_partition"] == ""
    assert payload["boot_payload"]["soc"] == "t8132"
    assert payload["macos_compatibility"]["is_tahoe_or_newer"] is True


