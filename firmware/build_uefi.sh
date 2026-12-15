#!/usr/bin/env bash
# Native macOS ARM64 LLVM (CLANGDWARF) build script for AsiWinPkg -> ASI_WIN_EFI.fd
# Usage:
#   ./build_uefi.sh [--soc qemu-virt|t6041|t6040|t8112|t8132] [--pl011|--hvc] [--selftest|--no-selftest] [--quiet|--verbose] [--secure-boot] [--default-keys-dir DIR] [--no-tpm2] [DEBUG|RELEASE]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
# shellcheck source=../tools/env.sh
source "$REPO_ROOT/tools/env.sh"

SOC="QEMU_VIRT"
CONSOLE_MODE=""
SELFTEST="AUTO"
QUIET_BOOT="AUTO"
SECURE_BOOT="FALSE"
DEFAULT_KEYS_DIR="NONE"
TPM2_ENABLE="TRUE"
TARGET="DEBUG"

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
        --selftest)    SELFTEST="TRUE" ;;
        --no-selftest) SELFTEST="FALSE" ;;
        --quiet)       QUIET_BOOT="TRUE" ;;
        --verbose)     QUIET_BOOT="FALSE" ;;
        --secure-boot) SECURE_BOOT="TRUE" ;;
        --default-keys-dir)
            shift
            DEFAULT_KEYS_DIR="${1:-}"
            if [ -z "$DEFAULT_KEYS_DIR" ] || [ ! -d "$DEFAULT_KEYS_DIR" ]; then
                echo "ERROR: --default-keys-dir '$DEFAULT_KEYS_DIR' does not exist" >&2
                exit 2
            fi
            DEFAULT_KEYS_DIR="$(cd "$DEFAULT_KEYS_DIR" && pwd -P)"
            if git -C "$DEFAULT_KEYS_DIR" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
                echo "ERROR: refusing --default-keys-dir inside a git worktree ($DEFAULT_KEYS_DIR)" >&2
                exit 2
            fi
            for kf in PK.der KEK.der db.der dbx.bin; do
                if [ ! -f "$DEFAULT_KEYS_DIR/$kf" ]; then
                    echo "ERROR: missing required default key file: $DEFAULT_KEYS_DIR/$kf" >&2
                    exit 2
                fi
            done
            SECURE_BOOT="TRUE"
            ;;
        --no-tpm2)     TPM2_ENABLE="FALSE" ;;
        DEBUG|RELEASE|NOOPT) TARGET="$1" ;;
        *) echo "Usage: $0 [--soc qemu-virt|t6041|t6040|t8112|t8132] [--pl011|--hvc] [--selftest|--no-selftest] [--quiet|--verbose] [--secure-boot] [--default-keys-dir DIR] [--no-tpm2] [DEBUG|RELEASE]" >&2; exit 2 ;;
    esac
    shift
done

if [ "$SELFTEST" = "AUTO" ]; then
    if [ "$TARGET" = "RELEASE" ]; then
        SELFTEST="FALSE"
    else
        SELFTEST="TRUE"
    fi
fi

if [ "$QUIET_BOOT" = "AUTO" ]; then
    if [ "$TARGET" = "RELEASE" ]; then
        QUIET_BOOT="TRUE"
    else
        QUIET_BOOT="FALSE"
    fi
fi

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

# Separate WORKSPACE per SoC/console/security profile on APFS dev volume (no spaces)
SOC_SLUG="$(echo "$SOC" | tr '[:upper:]' '[:lower:]')"
CON_SLUG=$([ "$CONSOLE_MODE" = "TRUE" ] && echo "pl011" || echo "hvc")
SB_SLUG=$([ "$SECURE_BOOT" = "TRUE" ] && echo "-sb" || echo "")
export WORKSPACE="$W11_DEV/edk2/ws-${SOC_SLUG}-${CON_SLUG}${SB_SLUG}"
mkdir -p "$WORKSPACE" "$W11_DEV/edk2/out" "$SCRIPT_DIR/build"

# Symlink EDK2 packages into WORKSPACE so FDF !include directives resolve cleanly
for entry in "$EDK2_DIR"/*; do
    name="$(basename "$entry")"
    case "$name" in Build|Conf) continue ;; esac
    [ -e "$WORKSPACE/$name" ] || ln -s "$entry" "$WORKSPACE/$name"
done
[ -e "$WORKSPACE/AsiWinPkg" ] || ln -s "$SCRIPT_DIR/AsiWinPkg" "$WORKSPACE/AsiWinPkg"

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

LOG_FILE="$W11_DEV/edk2/out/build-${SOC_SLUG}-${CON_SLUG}${SB_SLUG}-${TARGET}.log"
T0="$(python3 -c 'import time; print(time.monotonic())')"

echo "=== Building AsiWinPkg (SOC=$SOC CONSOLE_PL011=$CONSOLE_MODE SELFTEST=$SELFTEST QUIET_BOOT=$QUIET_BOOT SECURE_BOOT=$SECURE_BOOT DEFAULT_KEYS_DIR=$DEFAULT_KEYS_DIR TPM2=$TPM2_ENABLE TARGET=$TARGET TOOLCHAIN=$TOOLCHAIN JOBS=$NCPU) ==="
build -a AARCH64 -t "$TOOLCHAIN" -b "$TARGET" \
      -p AsiWinPkg/AsiWinPkg.dsc \
      -n "$NCPU" \
      -D "ASI_SOC=$SOC" \
      -D "ASI_CONSOLE_PL011=$CONSOLE_MODE" \
      -D "ASI_VGIC_SELFTEST=$SELFTEST" \
      -D "ASI_QUIET_BOOT=$QUIET_BOOT" \
      -D "SECURE_BOOT_ENABLE=$SECURE_BOOT" \
      -D "SECURE_BOOT_DEFAULT_KEYS_DIR=$DEFAULT_KEYS_DIR" \
      -D "TPM2_ENABLE=$TPM2_ENABLE" \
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

TGT_SLUG=""
if [ "$TARGET" = "RELEASE" ]; then
    TGT_SLUG="-release"
elif [ "$QUIET_BOOT" = "TRUE" ]; then
    TGT_SLUG="-quiet"
fi
FD_OUT="$W11_DEV/edk2/out/ASI_WIN_EFI-${SOC_SLUG}-${CON_SLUG}${SB_SLUG}${TGT_SLUG}.fd"
cp "$FD_SRC" "$FD_OUT"
cp "$FD_SRC" "$SCRIPT_DIR/build/ASI_WIN_EFI.fd"

echo "=== SUCCESS ==="
echo "Build time : ${ELAPSED}s"
echo "FD size    : ${FD_SIZE} bytes ($(python3 -c "print(f'{$FD_SIZE/1048576:.2f} MiB')"))"
echo "Header     : magic=ARM\\x64 (+0x38), image_size=${FD_SIZE}"
echo "Output     : $FD_OUT"
echo "Latest copy: $SCRIPT_DIR/build/ASI_WIN_EFI.fd"
