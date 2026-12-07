#!/usr/bin/env python3
"""
Smoke & QTest verification suite for Watari QEMU 11.1.2 Apple Silicon upgrades:
  - AICv1 backward compatibility (watari,aic-v1, 128 IRQs, 0x8000 MMIO)
  - AICv2 M2/T8112 emulation (apple,aic2, 4096 IRQs, EVENT at +0xC000)
  - AICv3 M4 Max T6041 emulation (apple,t6041-aic3, 4096 IRQs, EVENT at +0x40000, 16 CPUs)
  - High-PA 1 TB ram-base=0x10000000000 (42-bit+ PA) with 16 cores & RAM R/W verification
"""

import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

QEMU = os.environ.get(
    "QEMU", "/Volumes/w11-dev/qemu/watari-build/qemu-system-aarch64"
)

AIC_BASE = 0x0F004000
RAM_1TB = 0x10000000000

# AICv2 / AICv3 register offsets (4096 IRQs)
AIC2_VERSION  = 0x0000
AIC2_INFO1    = 0x0004
AIC2_INFO2    = 0x0008
AIC2_INFO3    = 0x000C
AIC2_RESET    = 0x0010
AIC2_CONFIG   = 0x0014
AIC2_IRQ_CFG  = 0x2000
AIC2_SW_SET   = 0x6000
AIC2_SW_CLR   = 0x6200
AIC2_MASK_SET = 0x6400
AIC2_MASK_CLR = 0x6600
AIC2_HW_STATE = 0x6800


class QTestClient:
    """Minimal synchronous client for QEMU's qtest protocol over a UNIX socket."""

    def __init__(self, extra_args):
        self.tmpdir = tempfile.TemporaryDirectory(prefix="watari-qtest-")
        self.sock_path = os.path.join(self.tmpdir.name, "qtest.sock")
        self.srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.srv.bind(self.sock_path)
        self.srv.listen(1)
        self.srv.settimeout(15.0)

        cmd = [
            QEMU,
            "-accel", "qtest",
            "-display", "none",
            "-serial", "none",
            "-monitor", "none",
            "-qtest", f"unix:{self.sock_path}",
            *extra_args,
        ]
        self.proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            self.conn, _ = self.srv.accept()
            self.conn.settimeout(10.0)
            self.rfile = self.conn.makefile("r", encoding="ascii")
        except Exception:
            stderr = self.proc.stderr.read() if self.proc.poll() is not None else ""
            self.close()
            raise RuntimeError(f"QEMU failed to connect to qtest socket: {stderr}")

    def cmd(self, line: str) -> str:
        self.conn.sendall((line + "\n").encode("ascii"))
        resp = self.rfile.readline()
        if not resp:
            raise RuntimeError(f"EOF from qtest after command: {line!r}")
        return resp.strip()

    def readl(self, addr: int) -> int:
        resp = self.cmd(f"readl 0x{addr:x}")
        parts = resp.split()
        assert parts[0] == "OK", f"readl 0x{addr:x} failed: {resp}"
        return int(parts[1], 0)

    def readq(self, addr: int) -> int:
        resp = self.cmd(f"readq 0x{addr:x}")
        parts = resp.split()
        assert parts[0] == "OK", f"readq 0x{addr:x} failed: {resp}"
        return int(parts[1], 0)

    def writel(self, addr: int, val: int) -> None:
        resp = self.cmd(f"writel 0x{addr:x} 0x{val:x}")
        assert resp == "OK", f"writel 0x{addr:x} 0x{val:x} failed: {resp}"

    def close(self):
        for obj in ("rfile", "conn", "srv"):
            h = getattr(self, obj, None)
            if h is not None:
                try:
                    h.close()
                except OSError:
                    pass
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.tmpdir.cleanup()

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        self.close()


def dump_dtb_dts(machine_opts: str, extra_args=None) -> str:
    extra_args = extra_args or []
    with tempfile.TemporaryDirectory(prefix="watari-dtb-") as td:
        dtb = os.path.join(td, "virt.dtb")
        cmd = [
            QEMU,
            "-M", f"{machine_opts},dumpdtb={dtb}",
            "-display", "none",
            "-serial", "none",
            "-monitor", "none",
            *extra_args,
        ]
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
        assert res.returncode == 0, (
            f"QEMU dumpdtb failed (rc={res.returncode}):\n"
            f"CMD: {' '.join(cmd)}\nSTDERR: {res.stderr}"
        )
        assert os.path.exists(dtb) and os.path.getsize(dtb) > 0, "Empty DTB"
        # Validate FDT magic (0xd00dfeed)
        with open(dtb, "rb") as f:
            magic, totalsize = struct.unpack(">II", f.read(8))
        assert magic == 0xD00DFEED, f"Invalid FDT magic: 0x{magic:08x}"
        assert totalsize >= 1024, f"Suspiciously small FDT: {totalsize}"

        dts = subprocess.run(
            ["dtc", "-I", "dtb", "-O", "dts", dtb],
            capture_output=True,
            text=True,
            timeout=15,
        )
        assert dts.returncode == 0, f"dtc failed: {dts.stderr}"
        return dts.stdout


def test_dtb_m4_max_aic3_1tb():
    print("[1/5] Testing M4 Max (T6041) AICv3 + 1TB ram-base + 16 CPUs DTB...")
    # Test WITHOUT explicit -cpu flag (verifies default CPU auto-selects 42-bit+ PA 'max')
    dts = dump_dtb_dts(
        "virt,virtualization=on,gic-version=3,aic=on,aic-version=3,"
        "ram-base=0x10000000000,highmem=on",
        ["-accel", "tcg", "-smp", "16", "-m", "2G"],
    )
    assert 'compatible = "apple,t6041-aic3", "apple,aic2";' in dts, (
        "Missing apple,t6041-aic3 / apple,aic2 compatible in DTB"
    )
    assert 'reg-names = "core", "event";' in dts, "Missing reg-names core/event"
    # Core: 0x0f004000 size 0x40000; Event: 0x0f044000 size 0x4000
    assert (
        "reg = <0x00 0xf004000 0x00 0x40000 0x00 0xf044000 0x00 0x4000>;" in dts
    ), "Unexpected AICv3 reg ranges in DTB"
    assert "watari,num-irq = <0x1000>;" in dts, "Expected 4096 IRQs for AICv3"
    assert "watari,num-cpu = <0x10>;" in dts, "Expected 16 CPUs in AICv3 node"
    assert "watari,event-offset = <0x40000>;" in dts, "Expected event-offset 0x40000"
    assert "memory@10000000000 {" in dts, "Missing memory@10000000000 node"
    assert "reg = <0x100 0x00 0x00 0x80000000>;" in dts, (
        "Expected 2 GiB RAM at 0x10000000000"
    )
    cpu_count = dts.count('device_type = "cpu";')
    assert cpu_count == 16, f"Expected 16 CPU nodes in DTB, found {cpu_count}"
    print("  PASS: M4 Max AICv3 DTB (apple,t6041-aic3, dual reg, 16 CPUs, 1 TB RAM)")


def test_dtb_aic2_and_aic1():
    print("[2/5] Testing AICv2 (M2) and AICv1 (M1 compat) DTBs...")
    dts2 = dump_dtb_dts(
        "virt,virtualization=on,gic-version=3,aic=on,aic-version=2,highmem=on",
        ["-cpu", "max", "-accel", "tcg", "-smp", "8", "-m", "512M"],
    )
    assert 'compatible = "apple,aic2", "watari,aic-v2";' in dts2
    assert (
        "reg = <0x00 0xf004000 0x00 0xc000 0x00 0xf010000 0x00 0x4000>;" in dts2
    )
    assert "watari,num-irq = <0x1000>;" in dts2
    assert "watari,event-offset = <0xc000>;" in dts2

    dts1 = dump_dtb_dts(
        "virt,virtualization=on,gic-version=3,aic=on",
        ["-cpu", "max", "-accel", "tcg", "-smp", "4", "-m", "512M"],
    )
    assert 'compatible = "watari,aic-v1";' in dts1
    assert "reg = <0x00 0xf004000 0x00 0x8000>;" in dts1
    assert "watari,num-irq = <0x80>;" in dts1
    print("  PASS: AICv2 (apple,aic2, +0xC000) and AICv1 (watari,aic-v1, 128 IRQs) DTBs")


def probe_aic_v23(version: int, event_off: int, smp: int, ram_base: int):
    machine = (
        f"virt,virtualization=on,gic-version=3,aic=on,aic-version={version},"
        f"highmem=on"
    )
    if ram_base:
        machine += f",ram-base=0x{ram_base:x}"

    with QTestClient(["-M", machine, "-cpu", "max", "-smp", str(smp), "-m", "2G"]) as q:
        # 1. VERSION, INFO1, INFO3, CONFIG + 64-bit readq check
        ver = q.readl(AIC_BASE + AIC2_VERSION)
        info1 = q.readl(AIC_BASE + AIC2_INFO1)
        info3 = q.readl(AIC_BASE + AIC2_INFO3)
        cfg = q.readl(AIC_BASE + AIC2_CONFIG)
        assert ver == version, f"VERSION got {ver}, expected {version}"
        assert (info1 & 0xFFFF) == 4096, f"INFO1 NR_IRQ got {info1 & 0xFFFF}"
        assert ((info1 >> 24) & 0xF) == 0, f"INFO1 LAST_DIE got {(info1 >> 24) & 0xF}"
        assert (info3 & 0xFFFF) == 4096, f"INFO3 MAX_IRQ got {info3 & 0xFFFF}"
        assert ((info3 >> 24) & 0xF) == 1, f"INFO3 MAX_DIE got {(info3 >> 24) & 0xF}"
        assert cfg == 1, f"CONFIG reset value got {cfg}, expected 1"

        ver_info1 = q.readq(AIC_BASE + AIC2_VERSION)
        assert ver_info1 == (version | (info1 << 32)), (
            f"readq(0x0) got 0x{ver_info1:x}"
        )

        # 2. Test both low IRQ (2) and high IRQs > 1024 (1097 = M1 Pro UART0, 3500 = near top)
        for irq in (2, 1097, 3500):
            word_off = (irq // 32) * 4
            bit = 1 << (irq % 32)

            # Default masked and target CPU 0
            assert q.readl(AIC_BASE + AIC2_MASK_SET + word_off) == 0xFFFFFFFF
            assert q.readl(AIC_BASE + AIC2_IRQ_CFG + 4 * irq) == 0

            # Raise via SW_SET while masked -> EVENT must be 0
            q.writel(AIC_BASE + AIC2_SW_SET + word_off, bit)
            assert (q.readl(AIC_BASE + AIC2_SW_SET + word_off) & bit) != 0
            assert q.readl(AIC_BASE + event_off) == 0

            # Route to highest CPU (smp - 1) -> QTest runs as CPU 0 so EVENT must stay 0
            q.writel(AIC_BASE + AIC2_IRQ_CFG + 4 * irq, smp - 1)
            assert q.readl(AIC_BASE + AIC2_IRQ_CFG + 4 * irq) == smp - 1
            q.writel(AIC_BASE + AIC2_MASK_CLR + word_off, bit)
            assert (q.readl(AIC_BASE + AIC2_MASK_SET + word_off) & bit) == 0
            assert q.readl(AIC_BASE + event_off) == 0

            # Route back to CPU 0 -> EVENT at +event_off delivers (1<<16)|irq and auto-masks!
            q.writel(AIC_BASE + AIC2_IRQ_CFG + 4 * irq, 0)
            ev = q.readl(AIC_BASE + event_off)
            expected_ev = (1 << 16) | irq
            assert ev == expected_ev, (
                f"AICv{version} EVENT@+0x{event_off:x} for IRQ {irq}: "
                f"got 0x{ev:x}, expected 0x{expected_ev:x}"
            )
            # Auto-masked: MASK bit set again, second EVENT read returns 0
            assert (q.readl(AIC_BASE + AIC2_MASK_SET + word_off) & bit) != 0
            assert q.readl(AIC_BASE + event_off) == 0

            # Test CONFIG enable gating (CONFIG=0 suppresses delivery)
            q.writel(AIC_BASE + AIC2_CONFIG, 0)
            assert q.readl(AIC_BASE + AIC2_CONFIG) == 0
            q.writel(AIC_BASE + AIC2_MASK_CLR + word_off, bit)
            assert q.readl(AIC_BASE + event_off) == 0
            q.writel(AIC_BASE + AIC2_CONFIG, 1)
            assert q.readl(AIC_BASE + event_off) == expected_ev

            # SW_CLR clears software pending bit -> unmasking delivers nothing
            q.writel(AIC_BASE + AIC2_SW_CLR + word_off, bit)
            assert (q.readl(AIC_BASE + AIC2_SW_SET + word_off) & bit) == 0
            q.writel(AIC_BASE + AIC2_MASK_CLR + word_off, bit)
            assert q.readl(AIC_BASE + event_off) == 0
            # Re-mask cleanly
            q.writel(AIC_BASE + AIC2_MASK_SET + word_off, bit)

        # 3. Soft reset via RESET register restores defaults
        q.writel(AIC_BASE + AIC2_IRQ_CFG + 4 * 1097, 7)
        q.writel(AIC_BASE + AIC2_MASK_CLR + (1097 // 32) * 4, 1 << (1097 % 32))
        q.writel(AIC_BASE + AIC2_RESET, 1)
        assert q.readl(AIC_BASE + AIC2_IRQ_CFG + 4 * 1097) == 0
        assert q.readl(AIC_BASE + AIC2_MASK_SET + (1097 // 32) * 4) == 0xFFFFFFFF
        assert q.readl(AIC_BASE + AIC2_CONFIG) == 1

        # 4. If 1 TB ram-base is active, verify RAM R/W at bottom & top of 2 GiB window!
        if ram_base:
            q.writel(ram_base, 0xCAFEBABE)
            q.writel(ram_base + 0x7FFFFFFC, 0xDEADBEEF)
            assert q.readl(ram_base) == 0xCAFEBABE
            assert q.readl(ram_base + 0x7FFFFFFC) == 0xDEADBEEF


def test_qtest_aic2():
    print("[3/5] Running QTest register probes for AICv2 (+0xC000, 4096 IRQs, 8 CPUs)...")
    probe_aic_v23(version=2, event_off=0xC000, smp=8, ram_base=0)
    print("  PASS: AICv2 register probes (INFO1/INFO3/CONFIG/IRQ_CFG/MASK/SW/EVENT@+0xC000/RESET)")


def test_qtest_aic3_m4_1tb():
    print("[4/5] Running QTest register probes for AICv3 T6041 (+0x40000, 4096 IRQs, 16 CPUs, 1 TB RAM)...")
    probe_aic_v23(version=3, event_off=0x40000, smp=16, ram_base=RAM_1TB)
    print("  PASS: AICv3 T6041 register probes (+0x40000, 16 cores) + 1 TB RAM R/W")


def test_invalid_aic_version():
    print("[5/5] Testing invalid aic-version rejection...")
    for bad in ("0", "4"):
        res = subprocess.run(
            [
                QEMU,
                "-M", f"virt,gic-version=3,aic=on,aic-version={bad}",
                "-display", "none", "-serial", "none", "-monitor", "none",
            ],
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert res.returncode != 0, f"Expected failure for aic-version={bad}"
        assert "Invalid aic-version value" in res.stderr, res.stderr
    print("  PASS: Invalid aic-version values cleanly rejected")


def main():
    test_dtb_m4_max_aic3_1tb()
    test_dtb_aic2_and_aic1()
    test_qtest_aic2()
    test_qtest_aic3_m4_1tb()
    test_invalid_aic_version()
    print("\nALL M4 MAX / M2 WATARI QEMU TESTS PASSED!")


if __name__ == "__main__":
    main()
