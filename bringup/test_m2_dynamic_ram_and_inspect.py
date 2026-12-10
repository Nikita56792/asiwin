#!/usr/bin/env python3
"""Unit tests for dynamic RAM mapping (m2_live_l2.py) and dynamic FB / crash triage (m2_win_inspect.py)."""
from __future__ import annotations

import struct
import sys
import types
from pathlib import Path

import pytest

BRINGUP_DIR = Path(__file__).resolve().parent
if str(BRINGUP_DIR) not in sys.path:
    sys.path.insert(0, str(BRINGUP_DIR))

import m2_live_l2 as l2  # noqa: E402
import m2_win_inspect as insp  # noqa: E402

MIB = 1024 * 1024
GIB = 1024 * MIB


class TestDynamicRamLayout:
    # Real live M2 Air 16 GiB J413 boot_args values (from mac14_2_l1_probe.json)
    PHYS_BASE = 0x801FBC000
    MEM_SIZE_16G = 16581836800  # ram_end = 0xBDE568000
    HW_FB_BASE = 0xBE18B0000
    FB_DEPTH_30 = 65566  # depth & 0xFF == 30

    def test_p_heapblock_set_limit_opcode_verified(self) -> None:
        assert l2.P_HEAPBLOCK_SET_LIMIT == 0x604
        proxy_py = Path("/Volumes/w11-dev/m1n1/asahi-m1n1/proxyclient/m1n1/proxy.py")
        if proxy_py.is_file():
            text = proxy_py.read_text(encoding="utf-8", errors="ignore")
            assert "P_HEAPBLOCK_SET_LIMIT = 0x604" in text

    def test_16gb_j413_max_ram_no_winram(self) -> None:
        layout = l2.compute_dynamic_ram_layout(
            phys_base=self.PHYS_BASE,
            mem_size=self.MEM_SIZE_16G,
            heap_top=0x809060000,
            fb_width=2560,
            fb_height=1664,
            fb_stride=10240,
            hw_fb_base=self.HW_FB_BASE,
            fb_depth=self.FB_DEPTH_30,
            ram_gb="max",
        )
        assert layout["ram_end"] == 0xBDE568000
        assert layout["guest_ram_base"] == 0x810000000
        assert layout["fb_size"] == 0x1040000  # 16.25 MiB
        assert layout["fb_base"] == 0xBDC000000
        assert layout["fw_addr"] == 0xBDD100000
        assert layout["fw_addr"] + MIB <= layout["ram_end"]
        assert layout["guest_ram_size"] == 15552 * MIB  # 15.1875 GiB exact
        assert pytest.approx(layout["guest_ram_size"] / GIB, rel=1e-9) == 15.1875

    def test_16gb_j413_max_ram_with_winram(self) -> None:
        winram_bytes = 735051776  # real 701 MiB winram.img
        layout = l2.compute_dynamic_ram_layout(
            phys_base=self.PHYS_BASE,
            mem_size=self.MEM_SIZE_16G,
            heap_top=0x809060000,
            fb_width=2560,
            fb_height=1664,
            fb_stride=10240,
            hw_fb_base=self.HW_FB_BASE,
            fb_depth=self.FB_DEPTH_30,
            ram_gb="max",
            winram_size=winram_bytes,
        )
        assert layout["guest_ram_base"] == 0x810000000
        assert layout["guest_ram_size"] == 14848 * MIB  # 14.50 GiB exact
        assert pytest.approx(layout["guest_ram_size"] / GIB, rel=1e-9) == 14.50
        assert layout["ramdisk_base"] == layout["guest_ram_base"] + layout["guest_ram_size"]
        assert layout["ramdisk_base"] + layout["ramdisk_total"] <= layout["ceiling_pa"]

    def test_16gb_j413_ram_gb_8_identical_compat(self) -> None:
        layout = l2.compute_dynamic_ram_layout(
            phys_base=self.PHYS_BASE,
            mem_size=self.MEM_SIZE_16G,
            heap_top=0x809060000,
            fb_width=2560,
            fb_height=1664,
            fb_stride=10240,
            hw_fb_base=self.HW_FB_BASE,
            fb_depth=self.FB_DEPTH_30,
            ram_gb="8",
        )
        assert layout["guest_ram_size"] == 8 * GIB
        assert layout["guest_ram_base"] == 0x810000000

    def test_16gb_j415_15inch_panel(self) -> None:
        # 15" M2 Air J415: 2880x1864, stride 11520 -> 20.50 MiB (0x1480000)
        layout = l2.compute_dynamic_ram_layout(
            phys_base=self.PHYS_BASE,
            mem_size=self.MEM_SIZE_16G,
            heap_top=0x809060000,
            fb_width=2880,
            fb_height=1864,
            fb_stride=11520,
            hw_fb_base=self.HW_FB_BASE,
            fb_depth=self.FB_DEPTH_30,
            ram_gb="max",
            mtp_fw_size=80 * 1024,
        )
        assert layout["fb_size"] == 0x1480000
        assert layout["fb_base"] == 0xBDC000000
        assert layout["fw_addr"] == 0xBDD500000
        assert layout["fw_addr"] + 80 * 1024 < layout["ram_end"]
        assert layout["guest_ram_size"] == 15552 * MIB

    def test_8gb_and_24gb_m2_air_scaling(self) -> None:
        layout_8g = l2.compute_dynamic_ram_layout(
            phys_base=self.PHYS_BASE,
            mem_size=self.MEM_SIZE_16G - 8 * GIB,
            heap_top=0x809060000,
            fb_width=2560,
            fb_height=1664,
            fb_stride=10240,
            hw_fb_base=0x9E18B0000,
            fb_depth=self.FB_DEPTH_30,
            ram_gb="max",
        )
        assert layout_8g["fb_base"] == 0x9DC000000
        assert layout_8g["fw_addr"] == 0x9DD100000
        assert layout_8g["guest_ram_size"] == 7360 * MIB  # 7.1875 GiB

        layout_24g = l2.compute_dynamic_ram_layout(
            phys_base=self.PHYS_BASE,
            mem_size=self.MEM_SIZE_16G + 8 * GIB,
            heap_top=0x809060000,
            fb_width=2560,
            fb_height=1664,
            fb_stride=10240,
            hw_fb_base=0xDE18B0000,
            fb_depth=self.FB_DEPTH_30,
            ram_gb="max",
        )
        assert layout_24g["fb_base"] == 0xDDC000000
        assert layout_24g["fw_addr"] == 0xDDD100000
        assert layout_24g["guest_ram_size"] == 23744 * MIB  # 23.1875 GiB

    def test_high_heap_top_advances_guest_ram_base(self) -> None:
        layout = l2.compute_dynamic_ram_layout(
            phys_base=self.PHYS_BASE,
            mem_size=self.MEM_SIZE_16G,
            heap_top=0x80F100000,
            fb_width=2560,
            fb_height=1664,
            fb_stride=10240,
            hw_fb_base=self.HW_FB_BASE,
            fb_depth=self.FB_DEPTH_30,
            ram_gb="8",
        )
        assert layout["guest_ram_base"] == 0x812000000
        assert layout["guest_ram_base"] >= l2.align_up(0x80F100000 + 32 * MIB, 32 * MIB)

    def test_ram_gb_exceeding_ceiling_rejected(self) -> None:
        with pytest.raises(ValueError, match="exceeds safe dynamic DRAM ceiling"):
            l2.compute_dynamic_ram_layout(
                phys_base=self.PHYS_BASE,
                mem_size=self.MEM_SIZE_16G,
                heap_top=0x809060000,
                fb_width=2560,
                fb_height=1664,
                fb_stride=10240,
                hw_fb_base=self.HW_FB_BASE,
                fb_depth=self.FB_DEPTH_30,
                ram_gb="16",
            )

    def test_agx_wddm_flag_cli_and_default_isolation(self) -> None:
        assert l2.HV_WIN_FLAG_AGX_WDDM == (1 << 12) == 0x1000
        assert l2.AGX_WDDM_MIN_GUEST_RAM == 2 * GIB
        ap = l2.build_arg_parser()

        # Default flags stay untouched (AGX WDDM opt-in is strictly off)
        args_default = ap.parse_args(["boot-uefi", "--flags", "0xF"])
        assert args_default.agx_wddm is False
        assert l2.resolve_hv_win_flags(args_default) == 0xF
        assert (l2.resolve_hv_win_flags(args_default) & l2.HV_WIN_FLAG_AGX_WDDM) == 0

        # --agx-wddm sets bit 12 (0x1000) cleanly alongside other flags
        args_wddm = ap.parse_args(["boot-uefi", "--flags", "0xF", "--enable-tpm", "--tso", "--agx-wddm"])
        assert args_wddm.agx_wddm is True
        assert l2.resolve_hv_win_flags(args_wddm) == (0xF | 0x20 | 0x40 | 0x1000)

        # Direct hex --flags 0x100F also works without --agx-wddm
        args_hex = ap.parse_args(["boot-uefi", "--flags", "0x100F"])
        assert l2.resolve_hv_win_flags(args_hex) == 0x100F


class TestWinInspectDynamicFbAndCrashTriage:
    def test_safety_ban_preserved(self) -> None:
        assert "m1n1.setup" not in sys.modules
        assert "m1n1.hw.pmu" not in sys.modules
        insp._assert_no_m1n1_setup()

    def test_resolve_fb_geometry_live_j415_and_fallback(self) -> None:
        # Fallback in --fb-only mode (ba=None)
        base, w, h, stride = insp.resolve_fb_geometry()
        assert (base, w, h, stride) == (0xBE18B0000, 2560, 1664, 10240)

        # Explicit overrides in --fb-only mode
        base, w, h, stride = insp.resolve_fb_geometry(
            fb_addr_arg="0xbdc000000", width_arg=2880, height_arg=1864
        )
        assert (base, w, h, stride) == (0xBDC000000, 2880, 1864, 11520)

        # Live boot_args (15" J415)
        fake_ba = types.SimpleNamespace(
            video=types.SimpleNamespace(base=0xBE2000000, width=2880, height=1864, stride=11520)
        )
        base, w, h, stride = insp.resolve_fb_geometry(ba=fake_ba)
        assert (base, w, h, stride) == (0xBE2000000, 2880, 1864, 11520)

        # Profile fallbacks for Mac16,13 (T8132 15" 2880x1864 @ 0x103E0BB0000), T6040, and Mac16,5 (T6041 16" 3456x2234)
        assert insp.resolve_fb_geometry(profile="Mac16,13") == (0x103E0BB0000, 2880, 1864, 11520)
        assert insp.resolve_fb_geometry(profile="j715") == (0x103E0BB0000, 2880, 1864, 11520)
        assert insp.resolve_fb_geometry(profile="t8132") == (0x103E0BB0000, 2880, 1864, 11520)
        assert insp.resolve_fb_geometry(profile="t6041") == (0x10BD1474000, 3456, 2234, 13824)
        with pytest.raises(ValueError, match="Unknown display profile"):
            insp.resolve_fb_geometry(profile="nonexistent_mac")

    def test_profile_metadata_and_auto_hw30_and_m1n1_heap_safety(self) -> None:
        # Verify M4 Mac16,13 / T8132 per-SoC metadata (never unmapped 0x103FE000000!)
        m4_meta = insp.get_profile_metadata("mac16_13")
        assert m4_meta is not None
        assert m4_meta["fb_base"] == 0x103E0BB0000
        assert m4_meta["width"] == 2880
        assert m4_meta["height"] == 1864
        assert m4_meta["stride"] == 11520
        assert m4_meta["depth"] == 0x1001E
        assert m4_meta["phys_base"] == 0x10002780000
        assert m4_meta["mem_size"] == 0x3D9A00000
        assert m4_meta["cpu_count"] == 10
        assert m4_meta["boot_cpu"] == 6
        assert insp.get_profile_metadata("j715") == m4_meta
        assert insp.get_profile_metadata("t8132") == m4_meta

        # M2 & M4 Max metadata preserved accurately
        m2_meta = insp.get_profile_metadata("mac14_2")
        assert m2_meta is not None and m2_meta["cpu_count"] == 8 and m2_meta["fb_base"] == 0xBE18B0000
        max_meta = insp.get_profile_metadata("t6041")
        assert max_meta is not None and max_meta["cpu_count"] == 16 and max_meta["fb_base"] == 0x10BD1474000

        # CRITICAL SAFETY: m1n1_heap MUST be 4 MiB (NEVER 128 MiB default that clobbers M4 guest RAM)
        assert insp.INSPECT_HEAP_SIZE == 2 * 1024 * 1024
        assert insp.INSPECT_M1N1_HEAP == 4 * 1024 * 1024
        src = Path(insp.__file__).read_text(encoding="utf-8")
        assert "m1n1_heap=INSPECT_M1N1_HEAP" in src
        assert "iface.dev.close()" in src

        # Auto-hw30 detection from live ba.video.depth or profile metadata depth
        ba_30 = types.SimpleNamespace(video=types.SimpleNamespace(depth=0x1001E))
        ba_32 = types.SimpleNamespace(video=types.SimpleNamespace(depth=32))
        assert insp.resolve_hw30(False, ba=ba_30) is True
        assert insp.resolve_hw30(False, ba=ba_32) is False
        assert insp.resolve_hw30(True, ba=ba_32) is True
        assert insp.resolve_hw30(False, no_hw30_arg=True, ba=ba_30, profile="mac16_13") is False
        assert insp.resolve_hw30(False, ba=None, profile="mac16_13") is True
        assert insp.resolve_hw30(False, ba=None, profile=None) is False

    def test_dump_fb_custom_dimensions_writes_valid_png(self, tmp_path: Path) -> None:
        w, h, stride = 16, 8, 64
        buf = bytearray(stride * h)
        # Put one red BGRX pixel at (0,0)
        buf[0:4] = bytes([0x10, 0x20, 0xF0, 0x00])

        class MockIface:
            def readmem(self, addr: int, size: int) -> bytes:
                off = addr - 0xBDC000000
                return bytes(buf[off : off + size])

        out_png = tmp_path / "fb.png"
        nb = insp.dump_fb(MockIface(), out_png, fb_base=0xBDC000000, native=True, width=w, height=h, stride=stride)
        assert nb == 1
        png = out_png.read_bytes()
        assert png[:8] == b"\x89PNG\r\n\x1a\n"
        ihdr_w, ihdr_h = struct.unpack_from(">II", png, 16)
        assert (ihdr_w, ihdr_h) == (w, h)

    def test_crash_triage_pe_kpcr_fp_chain_and_bugcheck(self) -> None:
        # Build synthetic kernel virtual address space
        nt_base = 0xFFFFF80010000000
        elr = nt_base + 0x2340
        sp = 0xFFFFF80020001000
        tpidr = 0xFFFFF80030000000

        # Synthetic PE32+ image with CodeView RSDS PDB name "ntkrnlmp.pdb"
        pe_img = bytearray(0x4000)
        pe_img[0:2] = b"MZ"
        struct.pack_into("<I", pe_img, 0x3C, 0x80)
        pe_img[0x80:0x84] = b"PE\x00\x00"
        opt_off = 0x80 + 24
        struct.pack_into("<H", pe_img, opt_off, 0x20B)  # PE32+
        struct.pack_into("<I", pe_img, 0x80 + 0x50, 0x400000)  # SizeOfImage
        # Debug directory at RVA 0x1000, size 28
        struct.pack_into("<II", pe_img, opt_off + 0xA0, 0x1000, 28)
        # IMAGE_DEBUG_DIRECTORY at 0x1000 -> type=2 (CodeView), size=48, addr=0x1100
        struct.pack_into("<III", pe_img, 0x1000 + 12, 2, 48, 0x1100)
        pe_img[0x1100 : 0x1104] = b"RSDS"
        pe_img[0x1100 + 24 : 0x1100 + 37] = b"ntkrnlmp.pdb\x00"

        # Synthetic KPCR at tpidr
        kpcr_mem = bytearray(0x200)
        struct.pack_into("<Q", kpcr_mem, 0x18, tpidr)  # Self
        struct.pack_into("<Q", kpcr_mem, 0x20, tpidr + 0x80)  # CurrentPrcb
        struct.pack_into("<Q", kpcr_mem, 0x88, 0xFFFFE00012345678)  # CurrentThread

        # Synthetic SP_EL1 stack with BugCheck 0x7B, UTF-16LE AppleAns.sys, and 3-frame x29 chain
        stack_mem = bytearray(0x1000)
        fp0 = sp + 0x100
        fp1 = sp + 0x180
        fp2 = sp + 0x220
        struct.pack_into("<QQ", stack_mem, 0x100, fp1, nt_base + 0x1200)
        struct.pack_into("<QQ", stack_mem, 0x180, fp2, nt_base + 0x1800)
        struct.pack_into("<QQ", stack_mem, 0x220, 0, nt_base + 0x1F00)
        # BugCheck 0x7B + 4 params at SP+0x20
        struct.pack_into("<5Q", stack_mem, 0x20, 0x7B, 0xFFFFF80044440000, 0xC0000034, 0, 0)
        # Module hint in UTF-16LE
        drv_str = "AppleAns.sys".encode("utf-16le")
        stack_mem[0x300 : 0x300 + len(drv_str)] = drv_str

        regions = [
            (nt_base, bytes(pe_img)),
            (tpidr, bytes(kpcr_mem)),
            (sp, bytes(stack_mem)),
        ]

        def mock_read_gva(va: int, size: int) -> bytes | None:
            for base, data in regions:
                if base <= va and va + size <= base + len(data):
                    return data[va - base : va - base + size]
            return None

        regs = {
            "ELR_EL2": elr,
            "SPSR_EL2": 0x600003C5,
            "ESR_EL2": (0x25 << 26) | (1 << 25) | 0x4,  # DATA_ABORT_SAME_EL
            "FAR_EL2": 0x0,
            "SP_EL1": sp,
            "TPIDR_EL1": tpidr,
        }

        # Auto-discover x29 chain from SP_EL1
        summary = insp.run_crash_triage(regs, mock_read_gva)
        assert summary["read_only"] is True
        assert summary["esr_decoded"]["ec_name"] == "DATA_ABORT_SAME_EL"
        assert summary["faulting_image"]["pdb"] == "ntkrnlmp.pdb"
        assert summary["faulting_image"]["rva"] == 0x2340
        assert summary["kpcr"]["mapped"] is True
        assert summary["kpcr"]["current_thread"] == "0xffffe00012345678"
        assert summary["primary_bugcheck"]["code"] == 0x7B
        assert summary["primary_bugcheck"]["name"] == "INACCESSIBLE_BOOT_DEVICE"
        assert "AppleAns.sys" in summary["module_strings"]
        assert len(summary["backtrace"]) == 3
        assert summary["backtrace"][0]["fp"] == fp0
        assert summary["backtrace"][0]["module"] == "ntkrnlmp.pdb"
        assert summary["backtrace"][2]["lr"] == nt_base + 0x1F00

        text = insp.format_crash_triage(summary)
        assert "INACCESSIBLE_BOOT_DEVICE" in text
        assert "ntkrnlmp.pdb" in text
        assert "AppleAns.sys" in text
        assert "3 ARM64 x29 frame(s)" in text

    def test_ki_bugcheck_data_and_ps_loaded_module_list_export_parsing(self) -> None:
        # Build synthetic ntoskrnl.exe PE32+ image with Export Directory at OptionalHeader + 0x70
        nt_base = 0xFFFFF80040000000
        drv_base = 0xFFFFF80050000000
        sp = 0xFFFFF80060001000
        tpidr = 0xFFFFF80070000000

        pe_img = bytearray(0x8000)
        pe_img[0:2] = b"MZ"
        pe_off = 0x80
        struct.pack_into("<I", pe_img, 0x3C, pe_off)
        pe_img[pe_off : pe_off + 4] = b"PE\x00\x00"
        opt_off = pe_off + 24
        struct.pack_into("<H", pe_img, opt_off, 0x20B)  # PE32+
        struct.pack_into("<I", pe_img, pe_off + 0x50, 0x800000)  # SizeOfImage
        struct.pack_into("<I", pe_img, opt_off + 0x6C, 16)  # NumberOfRvaAndSizes
        # DataDirectory[0] (Export Directory) at OptionalHeader + 0x70
        exp_rva = 0x2000
        struct.pack_into("<II", pe_img, opt_off + 0x70, exp_rva, 0x400)

        # Export Directory layout: 4 sorted symbols including KiBugCheckData & PsLoadedModuleList
        dll_name_rva = 0x2100
        pe_img[dll_name_rva : dll_name_rva + 13] = b"ntoskrnl.exe\x00"

        ki_rva = 0x4000
        ps_rva = 0x4100
        sym_entries = [
            ("ExAllocatePool2", 0x3000),
            ("KiBugCheckData", ki_rva),
            ("PsLoadedModuleList", ps_rva),
            ("RtlCopyMemory", 0x3200),
        ]
        funcs_rva = 0x2040
        names_rva = 0x2060
        ords_rva = 0x2080
        struct.pack_into("<I", pe_img, exp_rva + 0x0C, dll_name_rva)
        struct.pack_into("<I", pe_img, exp_rva + 0x10, 1)  # Base
        struct.pack_into("<I", pe_img, exp_rva + 0x14, len(sym_entries))  # NumberOfFunctions
        struct.pack_into("<I", pe_img, exp_rva + 0x18, len(sym_entries))  # NumberOfNames
        struct.pack_into("<I", pe_img, exp_rva + 0x1C, funcs_rva)
        struct.pack_into("<I", pe_img, exp_rva + 0x20, names_rva)
        struct.pack_into("<I", pe_img, exp_rva + 0x24, ords_rva)

        str_cursor = 0x2120
        for idx, (sname, fn_rva) in enumerate(sym_entries):
            raw_s = sname.encode("ascii") + b"\x00"
            pe_img[str_cursor : str_cursor + len(raw_s)] = raw_s
            struct.pack_into("<I", pe_img, funcs_rva + idx * 4, fn_rva)
            struct.pack_into("<I", pe_img, names_rva + idx * 4, str_cursor)
            struct.pack_into("<H", pe_img, ords_rva + idx * 2, idx)
            str_cursor += len(raw_s)

        # Populate KiBugCheckData[0..4] (HAL_INITIALIZATION_FAILED = 0x5C)
        struct.pack_into(
            "<5Q",
            pe_img,
            ki_rva,
            0x0000005C,
            0x0000000000000110,
            0xFFFFF80040123456,
            0x00000000C0000001,
            0x0000000000000004,
        )

        # Populate PsLoadedModuleList (2 KLDR_DATA_TABLE_ENTRY nodes: ntoskrnl.exe -> AppleAns.sys)
        head_va = nt_base + ps_rva
        ent1_off = 0x4200
        ent2_off = 0x4300
        ent1_va = nt_base + ent1_off
        ent2_va = nt_base + ent2_off
        struct.pack_into("<QQ", pe_img, ps_rva, ent1_va, ent2_va)

        name1_off = 0x4400
        name1_u16 = "ntoskrnl.exe".encode("utf-16le")
        pe_img[name1_off : name1_off + len(name1_u16)] = name1_u16
        struct.pack_into("<QQ", pe_img, ent1_off, ent2_va, head_va)
        struct.pack_into("<QQI", pe_img, ent1_off + 0x30, nt_base, nt_base + 0x1000, 0x800000)
        struct.pack_into("<HHIQ", pe_img, ent1_off + 0x58, len(name1_u16), len(name1_u16), 0, nt_base + name1_off)

        name2_off = 0x4480
        name2_u16 = "AppleAns.sys".encode("utf-16le")
        pe_img[name2_off : name2_off + len(name2_u16)] = name2_u16
        struct.pack_into("<QQ", pe_img, ent2_off, head_va, ent1_va)
        struct.pack_into("<QQI", pe_img, ent2_off + 0x30, drv_base, drv_base + 0x400, 0x40000)
        struct.pack_into("<HHIQ", pe_img, ent2_off + 0x58, len(name2_u16), len(name2_u16), 0, nt_base + name2_off)

        # Synthetic third-party driver at ELR_EL2 (so ntoskrnl must be found via VBAR_EL12!)
        drv_img = bytearray(0x2000)
        drv_img[0:2] = b"MZ"
        struct.pack_into("<I", drv_img, 0x3C, 0x80)
        drv_img[0x80:0x84] = b"PE\x00\x00"
        struct.pack_into("<H", drv_img, 0x80 + 24, 0x20B)
        struct.pack_into("<I", drv_img, 0x80 + 0x50, 0x40000)

        regions = [
            (nt_base, bytes(pe_img)),
            (drv_base, bytes(drv_img)),
            (sp, bytes(0x1000)),
            (tpidr, bytes(0x200)),
        ]

        def mock_read_gva(va: int, size: int) -> bytes | None:
            for base, data in regions:
                if base <= va and va + size <= base + len(data):
                    return data[va - base : va - base + size]
            return None

        regs = {
            "ELR_EL2": drv_base + 0x1234,
            "VBAR_EL12": nt_base + 0x1800,
            "SPSR_EL2": 0x600003C5,
            "ESR_EL2": (0x25 << 26) | (1 << 25) | 0x4,
            "FAR_EL2": 0x0,
            "SP_EL1": sp,
            "TPIDR_EL1": tpidr,
        }

        summary = insp.run_crash_triage(regs, mock_read_gva)
        kbd = summary["ki_bugcheck_data"]
        assert kbd is not None
        assert kbd["active"] is True
        assert kbd["code"] == 0x5C
        assert kbd["name"] == "HAL_INITIALIZATION_FAILED"
        assert kbd["p1"] == "0x0000000000000110"
        assert kbd["p4"] == "0x0000000000000004"
        assert kbd["ntoskrnl_dll_name"] == "ntoskrnl.exe"
        assert summary["primary_bugcheck"]["source"] == "KiBugCheckData"
        assert summary["primary_bugcheck"]["code"] == 0x5C

        psml = summary["ps_loaded_module_list"]
        assert psml is not None
        assert psml["count"] == 2
        assert [m["name"] for m in psml["modules"]] == ["ntoskrnl.exe", "AppleAns.sys"]

        text = insp.format_crash_triage(summary)
        assert "KiBugCheck:" in text
        assert "HAL_INITIALIZATION_FAILED" in text
        assert "PsModules : 2 loaded" in text

    def test_exc_handler_registration_and_all_cpus_sweep(self) -> None:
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

        def make_exc_bytes(cpu_id: int, mpidr: int, elr: int, x0: int) -> bytes:
            vals = [0] * 46
            vals[0] = x0
            vals[29] = 0
            vals[30] = elr + 4
            vals[32] = 0x600003C5  # spsr
            vals[33] = elr         # elr
            vals[34] = (0x01 << 26) | (1 << 25)  # WFx_TRAP
            vals[35] = 0           # far
            vals[37] = 0x1000      # sp_el0
            vals[38] = 0xFFFFF80020001000  # sp_el1
            vals[40] = cpu_id
            vals[41] = mpidr
            return struct.pack("<46Q", *vals)

        exc_blobs = {
            0x100001000: make_exc_bytes(6, 0x10100, 0xFFFFF80010000100, 0x6666),
            0x100002000: make_exc_bytes(0, 0x00000, 0xFFFFF80010000200, 0x1111),
        }

        class FakeDev:
            timeout = 5.0
            closed = False

            def close(self) -> None:
                self.closed = True

        class FakeIface:
            def __init__(self) -> None:
                self.dev = FakeDev()
                self.handlers: dict[tuple[object, object], object] = {}
                self.pending_cpu = 6

            def set_handler(self, reason: object, code: object, fn: object) -> None:
                self.handlers[(reason, code)] = fn

            def readmem(self, addr: int, size: int) -> bytes:
                return exc_blobs[addr][:size]

            def wait_and_handle_boot(self) -> None:
                ptr = 0x100001000 if self.pending_cpu == 6 else 0x100002000
                fn = self.handlers[(FakeSTART.HV, 5)]
                fn(FakeSTART.HV, 5, ptr)  # type: ignore[operator]

        class FakeProxy:
            def __init__(self, iface: FakeIface) -> None:
                self.iface = iface
                self.switch_history: list[int] = []
                self.exits: list[int] = []

            def hv_switch_cpu(self, cpu: int) -> bool:
                self.switch_history.append(cpu)
                if cpu in (0, 6):
                    self.iface.pending_cpu = cpu
                    return True
                return False

            def exit(self, code: int) -> None:
                self.exits.append(code)

        class FakeUtils:
            def __init__(self, iface: FakeIface) -> None:
                self.iface = iface

            def mrs(self, sr: str) -> int:
                if sr == "ELR_EL2":
                    return 0xFFFFF80010000100 if self.iface.pending_cpu == 6 else 0xFFFFF80010000200
                if sr == "SP_EL1":
                    return 0xFFFFF80020001000
                if sr == "TPIDR_EL1":
                    return 0xFFFFF80030000000 + self.iface.pending_cpu * 0x1000
                return 0

        iface = FakeIface()
        events = insp.register_exc_handlers(iface, FakeSTART, FakeEXC)
        # Verify all (START.HV, 1..7) and (START.EXCEPTION/EXCEPTION_LOWER, 0..3) registered
        for hv_c in range(1, 8):
            assert (FakeSTART.HV, hv_c) in iface.handlers
        for r in (FakeSTART.EXCEPTION, FakeSTART.EXCEPTION_LOWER):
            for c in range(0, 4):
                assert (r, FakeEXC(c)) in iface.handlers

        # Simulate initial HV_USER_INTERRUPT on boot CPU 6
        iface.handlers[(FakeSTART.HV, 3)](FakeSTART.HV, 3, 0x100001000)  # type: ignore[operator]
        init_exc = insp.read_latest_exc_info(iface, events)
        assert init_exc is not None
        assert init_exc["cpu_id"] == 6
        assert init_exc["x"]["X0"] == 0x6666

        p = FakeProxy(iface)
        u = FakeUtils(iface)
        cpus = insp.sweep_all_cpus(
            iface,
            p,
            u,
            cpu_count=10,
            events=events,
            read_gva_fn=lambda _va, _sz: None,
            sysreg_map={"ELR_EL2": "ELR_EL2", "SP_EL1": "SP_EL1", "TPIDR_EL1": "TPIDR_EL1"},
            initial_exc_info=init_exc,
        )
        active_ids = [c["cpu_id"] for c in cpus if c["active"]]
        assert active_ids == [0, 6]
        assert p.exits == [2, 2]  # switch to CPU 0, then restore back to orig CPU 6!
        assert p.switch_history[-1] == 6  # returned to original CPU 6!

        # Verify single-CPU safe fallback if hv_switch_cpu fails or times out
        class FailingProxy:
            def hv_switch_cpu(self, _cpu: int) -> bool:
                raise RuntimeError("rendezvous timeout")

            def exit(self, _code: int) -> None:
                pass

        fallback_cpus = insp.sweep_all_cpus(
            iface,
            FailingProxy(),
            u,
            cpu_count=10,
            events=events,
            read_gva_fn=lambda _va, _sz: None,
            sysreg_map={"ELR_EL2": "ELR_EL2", "SP_EL1": "SP_EL1", "TPIDR_EL1": "TPIDR_EL1"},
            initial_exc_info=init_exc,
        )
        assert any(c["cpu_id"] == 6 and c["active"] for c in fallback_cpus)
        assert any(c["cpu_id"] == 0 and not c["active"] and "rendezvous timeout" in c.get("error", "") for c in fallback_cpus)
