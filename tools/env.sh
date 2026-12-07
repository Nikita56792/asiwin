#!/usr/bin/env bash
# Unified environment for Native Windows 11 ARM64 on Apple Silicon (M4 Max / M2)
# Usage: source tools/env.sh

_ENV_SH_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
export W11_ROOT="$(cd "$_ENV_SH_DIR/.." && pwd)"
export W11_SOURCE="$W11_ROOT/source"
export W11_VENV="$W11_ROOT/.venv"
export W11_DEV="/Volumes/w11-dev"
export W11_SPARSEBUNDLE="/Volumes/Samsung SSD/w11-dev.sparsebundle"

# Auto-attach APFS sparsebundle on Samsung SSD if present and not yet mounted
if [ ! -d "$W11_DEV" ] && [ -e "$W11_SPARSEBUNDLE" ]; then
    hdiutil attach -nobrowse "$W11_SPARSEBUNDLE" >/dev/null 2>&1 || true
fi

# Put Homebrew LLVM 22 & Homebrew binaries ahead of /opt/devkitpro (prevents pkg-config/toolchain shadowing)
export PATH="$W11_VENV/bin:/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/opt/homebrew/sbin:$PATH"
export PKG_CONFIG_PATH="/opt/homebrew/lib/pkgconfig:/opt/homebrew/share/pkgconfig:/opt/homebrew/opt/glib/lib/pkgconfig:/opt/homebrew/opt/pixman/lib/pkgconfig"

# Three-layer QEMU emulator stack
export QEMU_STOCK="/opt/homebrew/bin/qemu-system-aarch64"
export QEMU_WATARI="$W11_DEV/qemu/watari-build/qemu-system-aarch64"
export QEMU_SPTM="$W11_DEV/qemu/sptm-build/qemu-system-aarch64"
export QEMU_SPTM_QTEST="$W11_DEV/qemu/sptm-build/tests/qtest/apple-aic-test"

# Shared data / workspace paths (no spaces — avoids EDK2/QEMU meson bugs)
export WATARI_DATA="$W11_DEV/watari-data"
export W11_RUNS="$W11_DEV/runs"
export W11_IMAGES="$W11_DEV/images"
export W11_M1N1_ASAHI="$W11_DEV/m1n1/asahi-m1n1"
export W11_M1N1_WINDOWS="$W11_DEV/m1n1/paulsmir-m1n1-windows"
