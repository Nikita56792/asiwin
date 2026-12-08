#!/usr/bin/env bash
# Native macOS ARM64 LLVM (CLANGDWARF) build script for AsiWinPkg -> ASI_WIN_EFI.fd
# Usage:
#   ./build_uefi.sh [--soc qemu-virt|t6041|t6040|t8112|t8132] [--pl011|--hvc] [--no-selftest]
#                   [--out-dir <dir>] [--ws-suffix <name>] [DEBUG|RELEASE]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
# shellcheck source=../tools/env.sh
source "$REPO_ROOT/tools/env.sh"

SOC="QEMU_VIRT"
CONSOLE_MODE=""
SELFTEST="TRUE"
SECURE_BOOT="FALSE"
TPM2_ENABLE="TRUE"
TARGET="DEBUG"
OUT_DIR=""
WS_SUFFIX=""

while [ $# -gt 0 ]; do
    case "$1" in
        --soc)
            shift
            case "${1:-}" in
                qemu-virt|QEMU_VIRT) SOC="QEMU_VIRT" ;;
                t6041|T6041|m4-max)  SOC="T6041" ;;
                t6040|T6040|m4-pro)  SOC="T6040" ;;
                t8112|T8112|m2)      SOC="T8112" ;;
                t8132|T8132|m4)      SOC="T8132" ;;
                *) echo "ERROR: unknown --soc '$1' (expected qemu-virt|t6041|t6040|t8112|t8132)" >&2; exit 2 ;;
            esac
            ;;
        --pl011)       CONSOLE_MODE="TRUE" ;;
        --hvc)         CONSOLE_MODE="FALSE" ;;
        --no-selftest) SELFTEST="FALSE" ;;
        --secure-boot) SECURE_BOOT="TRUE" ;;
        --no-tpm2)     TPM2_ENABLE="FALSE" ;;
        --out-dir)
            shift
            OUT_DIR="${1:-}"
            if [ -z "$OUT_DIR" ]; then
                echo "ERROR: --out-dir requires a path" >&2; exit 2
            fi
            ;;
        --ws-suffix)
            shift
            WS_SUFFIX="${1:-}"
            if [ -z "$WS_SUFFIX" ]; then
                echo "ERROR: --ws-suffix requires a non-empty suffix" >&2; exit 2
            fi
            ;;
        DEBUG|RELEASE|NOOPT) TARGET="$1" ;;
        *) echo "Usage: $0 [--soc qemu-virt|t6041|t6040|t8112|t8132] [--pl011|--hvc] [--no-selftest] [--out-dir <dir>] [--ws-suffix <name>] [DEBUG|RELEASE]" >&2; exit 2 ;;
    esac
    shift
done

if [ -z "$CONSOLE_MODE" ]; then
    if [ "$SOC" = "QEMU_VIRT" ]; then
        CONSOLE_MODE="TRUE"
    else
        CONSOLE_MODE="FALSE"
    fi
fi

EDK2_DIR="$W11_DEV/edk2/edk2"
if [ ! -d "$EDK2_DIR/BaseTools" ]; then
    echo "ERROR: EDK2 tree not found at $EDK2_DIR" >&2
    exit 1
fi

# Native macOS Homebrew LLVM 22 (CLANGDWARF) + iasl + nasm
BREW_PREFIX="$(brew --prefix)"
export TOOLCHAIN="CLANGDWARF"
export CLANG_BIN="$BREW_PREFIX/opt/llvm/bin/"
export CLANGDWARF_BIN="$CLANG_BIN"
export CLANGDWARF_DLL="$BREW_PREFIX/opt/llvm/lib/"
export CLANG_HOST_BIN=""
export IASL_PREFIX="$BREW_PREFIX/bin/"
export PYTHON_COMMAND="${PYTHON_COMMAND:-python3}"

# Separate WORKSPACE per SoC/console profile on APFS dev volume (no spaces)
SOC_SLUG="$(echo "$SOC" | tr '[:upper:]' '[:lower:]')"
CON_SLUG=$([ "$CONSOLE_MODE" = "TRUE" ] && echo "pl011" || echo "hvc")
OUT_DIR="${OUT_DIR:-$W11_DEV/edk2/out}"
if [ -n "$WS_SUFFIX" ]; then
    export WORKSPACE="$W11_DEV/edk2/ws-${WS_SUFFIX}-${SOC_SLUG}-${CON_SLUG}"
else
    export WORKSPACE="$W11_DEV/edk2/ws-${SOC_SLUG}-${CON_SLUG}"
fi
mkdir -p "$WORKSPACE" "$OUT_DIR" "$SCRIPT_DIR/build"

# Symlink EDK2 packages into WORKSPACE so FDF !include directives resolve cleanly
for entry in "$EDK2_DIR"/*; do
    name="$(basename "$entry")"
    case "$name" in Build|Conf) continue ;; esac
    [ -e "$WORKSPACE/$name" ] || ln -s "$entry" "$WORKSPACE/$name"
done
ln -sfn "$SCRIPT_DIR/AsiWinPkg" "$WORKSPACE/AsiWinPkg"

export CONF_PATH="$EDK2_DIR/Conf"
export PACKAGES_PATH="$EDK2_DIR:$SCRIPT_DIR"
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(date +%s)}"

cd "$EDK2_DIR"
set +u
set --
# shellcheck disable=SC1091
source edksetup.sh >/dev/null
set -u

NCPU="$(sysctl -n hw.ncpu)"
if [ ! -x "$EDK2_DIR/BaseTools/Source/C/bin/GenFw" ]; then
    make -C BaseTools -j"$NCPU" >/dev/null
fi

LOG_FILE="$OUT_DIR/build-${SOC_SLUG}-${CON_SLUG}-${TARGET}.log"
T0="$(python3 -c 'import time; print(time.monotonic())')"

echo "=== Building AsiWinPkg (SOC=$SOC CONSOLE_PL011=$CONSOLE_MODE SELFTEST=$SELFTEST TARGET=$TARGET TOOLCHAIN=$TOOLCHAIN JOBS=$NCPU) ==="
build -a AARCH64 -t "$TOOLCHAIN" -b "$TARGET" \
      -p AsiWinPkg/AsiWinPkg.dsc \
      -n "$NCPU" \
      -D "ASI_SOC=$SOC" \
      -D "ASI_CONSOLE_PL011=$CONSOLE_MODE" \
      -D "ASI_VGIC_SELFTEST=$SELFTEST" \
      2>&1 | tee "$LOG_FILE"

T1="$(python3 -c 'import time; print(time.monotonic())')"
ELAPSED="$(python3 -c "print(f'{$T1 - $T0:.2f}')")"

FD_SRC="$WORKSPACE/Build/AsiWin-AArch64/${TARGET}_${TOOLCHAIN}/FV/ASI_WIN_EFI.fd"
if [ ! -f "$FD_SRC" ]; then
    echo "ERROR: $FD_SRC was not produced" >&2
    exit 1
fi

# Verify ARM64 Linux Image header (magic "ARM\x64" at +0x38 and image_size == FD size)
FD_SIZE="$(stat -f %z "$FD_SRC")"
MAGIC="$(xxd -s 0x38 -l 4 -p "$FD_SRC")"
ISIZE="$(xxd -s 0x10 -l 8 -e -g 8 "$FD_SRC" | awk '{print $2}')"
if [ "$MAGIC" != "41524d64" ]; then
    echo "ERROR: bad ARM64 Image magic at +0x38: $MAGIC" >&2
    exit 1
fi
if [ $((16#$ISIZE)) -ne "$FD_SIZE" ]; then
    echo "ERROR: header image_size $((16#$ISIZE)) != FD size $FD_SIZE" >&2
    exit 1
fi

FD_OUT="$OUT_DIR/ASI_WIN_EFI-${SOC_SLUG}-${CON_SLUG}.fd"
cp "$FD_SRC" "$FD_OUT"
cp "$FD_SRC" "$SCRIPT_DIR/build/ASI_WIN_EFI.fd"

echo "=== SUCCESS ==="
echo "Build time : ${ELAPSED}s"
echo "FD size    : ${FD_SIZE} bytes ($(python3 -c "print(f'{$FD_SIZE/1048576:.2f} MiB')"))"
echo "Header     : magic=ARM\\x64 (+0x38), image_size=${FD_SIZE}"
echo "Output     : $FD_OUT"
echo "Latest copy: $SCRIPT_DIR/build/ASI_WIN_EFI.fd"
