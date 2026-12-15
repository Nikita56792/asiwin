#!/usr/bin/env bash
set -euo pipefail

# AsiWin Installer — Reproducible macOS arm64 .app & UDZO .dmg Packager
#
# Usage:
#   ./installer/scripts/build_dmg.sh [--skip-tests] [--no-volume-copy]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INSTALLER_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$INSTALLER_DIR/.." && pwd)"

# Prefer full Xcode toolchain when installed (provides SwiftUIMacros & Swift Testing)
if [[ -z "${DEVELOPER_DIR:-}" && -d "/Applications/Xcode.app/Contents/Developer" ]]; then
    export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
fi

DIST_DIR="$INSTALLER_DIR/dist"
APP_NAME="AsiWin Installer.app"
EXECUTABLE_NAME="AsiWinInstaller"
APP_BUNDLE="$DIST_DIR/$APP_NAME"
DMG_NAME="AsiWin-Installer-Dev-arm64.dmg"
DMG_PATH="$DIST_DIR/$DMG_NAME"
VOL_NAME="AsiWin Installer (Dev)"
TARGET_VOLUME="/Volumes/w11-dev"

SKIP_TESTS=0
COPY_TO_VOLUME=1
ALLOW_MISSING_DRIVERS=0
WDK_SIGNED_OVERRIDE=""
WDDM_DIR_OVERRIDE=""
BOREALIS_UMD_OVERRIDE=""
TARGET_SOC="universal"

EXPECTED_WDK_DRIVERS=(
    AppleAgx
    AppleAne
    AppleAns
    AppleAudio
    AppleBt
    AppleCamera
    AppleInput
    AppleMedia
    ApplePower
    AppleWlanBt
)

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Options:
  --skip-tests             Skip 'swift test' before building the release binary
  --no-volume-copy         Do not copy the final DMG to $TARGET_VOLUME/dist/
  --soc <id>               Target SoC hint: universal (default), t8112, t8132, t6040, t6041
  --wdk-signed <dir>       Explicit path to signed WDK drivers directory (10 bundles incl. AppleBt, AppleMedia+MFT, AppleAne)
  --wddm-dir <dir>         Optional path to Borealis AppleAgxWddm driver directory (.sys + .inf)
  --borealis-umd-dir <dir> Optional path to Borealis UMD bundle (AuroraD3D11Triton/AuroraD3D12/vulkan_asahi/dxvk/asahi_d3dkmt_icd.json)
  --allow-missing-drivers  Allow building DMG without embedding wdk-signed/ if unavailable
  -h, --help               Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --skip-tests)
            SKIP_TESTS=1
            shift
            ;;
        --no-volume-copy)
            COPY_TO_VOLUME=0
            shift
            ;;
        --soc)
            [[ $# -ge 2 ]] || { echo "[error] --soc requires a value (universal|t8112|t8132|t6040|t6041)" >&2; exit 2; }
            TARGET_SOC="$2"
            shift 2
            ;;
        --wdk-signed)
            [[ $# -ge 2 ]] || { echo "[error] --wdk-signed requires a directory path" >&2; exit 2; }
            WDK_SIGNED_OVERRIDE="$2"
            shift 2
            ;;
        --wddm-dir)
            [[ $# -ge 2 ]] || { echo "[error] --wddm-dir requires a directory path" >&2; exit 2; }
            WDDM_DIR_OVERRIDE="$2"
            shift 2
            ;;
        --borealis-umd-dir)
            [[ $# -ge 2 ]] || { echo "[error] --borealis-umd-dir requires a directory path" >&2; exit 2; }
            BOREALIS_UMD_OVERRIDE="$2"
            shift 2
            ;;
        --allow-missing-drivers)
            ALLOW_MISSING_DRIVERS=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "[error] Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

log() {
    printf '[asiwin-pkg] %s\n' "$*"
}

die() {
    printf '[asiwin-pkg] ERROR: %s\n' "$*" >&2
    exit 1
}

# Pre-flight checks
[[ "$(uname -s)" == "Darwin" ]] || die "This script must run on macOS."
command -v swift >/dev/null 2>&1 || die "swift toolchain not found in PATH."
command -v clang >/dev/null 2>&1 || die "clang compiler not found."
command -v otool >/dev/null 2>&1 || die "otool not found."
command -v hdiutil >/dev/null 2>&1 || die "hdiutil not found."
command -v codesign >/dev/null 2>&1 || die "codesign not found."
command -v xattr >/dev/null 2>&1 || die "xattr not found."
command -v plutil >/dev/null 2>&1 || die "plutil not found."
command -v shasum >/dev/null 2>&1 || die "shasum not found."

INFO_PLIST_SRC="$INSTALLER_DIR/Resources/Info.plist"
ICON_SCRIPT="$SCRIPT_DIR/generate_icon.swift"
[[ -f "$INFO_PLIST_SRC" ]] || die "Missing Info.plist at $INFO_PLIST_SRC"
[[ -f "$ICON_SCRIPT" ]] || die "Missing icon generator at $ICON_SCRIPT"

# Resolve and validate all 10 signed ARM64 WDK driver bundles (incl. AppleBt, AppleMedia+AppleMediaMft.dll, AppleAne)
validate_wdk_signed_dir() {
    local dir="$1"
    [[ -d "$dir" ]] || die "wdk-signed directory not found: $dir"
    local drv
    for drv in "${EXPECTED_WDK_DRIVERS[@]}"; do
        local drv_dir="$dir/$drv"
        [[ -d "$drv_dir" ]] || die "Missing signed driver bundle directory: $drv_dir"
        local has_sys has_inf has_cat
        has_sys="$(find "$drv_dir" -maxdepth 1 -type f ! -name '._*' -iname '*.sys' -print -quit)"
        has_inf="$(find "$drv_dir" -maxdepth 1 -type f ! -name '._*' -iname '*.inf' -print -quit)"
        has_cat="$(find "$drv_dir" -maxdepth 1 -type f ! -name '._*' -iname '*.cat' -print -quit)"
        if [[ -z "$has_sys" || -z "$has_inf" || -z "$has_cat" ]]; then
            die "Incomplete signed driver bundle in $drv_dir (requires .sys + .inf + .cat)"
        fi
        if [[ "$drv" == "AppleBt" ]]; then
            local req
            for req in AppleBt.inf AppleBt.sys applebt.cat; do
                if [[ -z "$(find "$drv_dir" -maxdepth 1 -type f ! -name '._*' -iname "$req" -print -quit)" ]]; then
                    die "Missing standalone Bluetooth BTHX file $req in $drv_dir"
                fi
            done
        elif [[ "$drv" == "AppleWlanBt" ]]; then
            local req
            for req in AppleWlanBt.inf AppleWlanBt.sys applewlanbt.cat; do
                if [[ -z "$(find "$drv_dir" -maxdepth 1 -type f ! -name '._*' -iname "$req" -print -quit)" ]]; then
                    die "Missing signed WLAN file $req in $drv_dir"
                fi
            done
        elif [[ "$drv" == "AppleMedia" ]]; then
            local req
            for req in AppleMedia.inf AppleMedia.sys AppleMediaMft.dll applemedia.cat; do
                if [[ -z "$(find "$drv_dir" -maxdepth 1 -type f ! -name '._*' -iname "$req" -print -quit)" ]]; then
                    die "Missing AppleMedia package file $req in $drv_dir"
                fi
            done
        elif [[ "$drv" == "AppleAne" ]]; then
            local req
            for req in AppleAne.inf AppleAne.sys appleane.cat; do
                if [[ -z "$(find "$drv_dir" -maxdepth 1 -type f ! -name '._*' -iname "$req" -print -quit)" ]]; then
                    die "Missing AppleAne package file $req in $drv_dir"
                fi
            done
        fi
    done
    [[ -f "$dir/AsiWinTestCert.cer" ]] || die "Missing test signing certificate: $dir/AsiWinTestCert.cer"
    [[ -f "$dir/wdk_build_manifest.json" ]] || die "Missing WDK build manifest: $dir/wdk_build_manifest.json"
}

WDK_SIGNED_SRC=""
if [[ -n "$WDK_SIGNED_OVERRIDE" ]]; then
    WDK_SIGNED_SRC="$WDK_SIGNED_OVERRIDE"
else
    WDK_CANDIDATES=()
    if [[ "$TARGET_SOC" == "t8132" || "$TARGET_SOC" == "t6040" || "$TARGET_SOC" == "t6041" ]]; then
        WDK_CANDIDATES+=("$TARGET_VOLUME/m4-stage/wdk-signed")
    fi
    WDK_CANDIDATES+=(
        "$TARGET_VOLUME/drivers-build/wdk-signed"
        "$TARGET_VOLUME/m4-stage/wdk-signed"
        "$TARGET_VOLUME/l4-stage/wdk-signed"
        "$REPO_ROOT/drivers/wdk-signed"
        "$INSTALLER_DIR/Resources/wdk-signed"
    )
    for cand in "${WDK_CANDIDATES[@]}"; do
        if [[ -d "$cand" ]]; then
            WDK_SIGNED_SRC="$cand"
            break
        fi
    done
fi

# Optional Borealis WDDM 3D driver (`AppleAgxWddm`) + Borealis UMDs discovery
WDDM_SRC=""
if [[ -n "$WDDM_DIR_OVERRIDE" ]]; then
    WDDM_SRC="$WDDM_DIR_OVERRIDE"
else
    WDDM_CANDIDATES=()
    if [[ "$TARGET_SOC" == "t8132" || "$TARGET_SOC" == "t6040" || "$TARGET_SOC" == "t6041" ]]; then
        WDDM_CANDIDATES+=("$TARGET_VOLUME/borealis-build/Glass-m4/build/apple-agx-wddm")
    fi
    WDDM_CANDIDATES+=(
        "$TARGET_VOLUME/borealis-build/Glass/build/apple-agx-wddm"
        "$TARGET_VOLUME/borealis-build/Glass-m4/build/apple-agx-wddm"
        "$INSTALLER_DIR/Resources/AppleAgxWddm"
    )
    for cand in "${WDDM_CANDIDATES[@]}"; do
        if [[ -f "$cand/AppleAgxWddm.sys" && -f "$cand/AppleAgxWddm.inf" ]]; then
            WDDM_SRC="$cand"
            break
        fi
    done
fi

BOREALIS_UMD_SRC=""
if [[ -n "$BOREALIS_UMD_OVERRIDE" ]]; then
    BOREALIS_UMD_SRC="$BOREALIS_UMD_OVERRIDE"
else
    UMD_CANDIDATES=(
        "$TARGET_VOLUME/borealis-build/out/borealis-umd-bundle-${TARGET_SOC}"
        "$TARGET_VOLUME/borealis-build/out/borealis-umd-bundle-t8112"
        "$INSTALLER_DIR/Resources/borealis-umd"
    )
    for cand in "${UMD_CANDIDATES[@]}"; do
        if [[ -d "$cand" && ( -f "$cand/vulkan_asahi.dll" || -f "$cand/AuroraD3D11Triton.dll" ) ]]; then
            BOREALIS_UMD_SRC="$cand"
            break
        fi
    done
fi

if [[ -n "$WDK_SIGNED_SRC" ]]; then
    log "Validating all ${#EXPECTED_WDK_DRIVERS[@]} signed ARM64 WDK driver bundles in $WDK_SIGNED_SRC..."
    validate_wdk_signed_dir "$WDK_SIGNED_SRC"
    log "Validated ${#EXPECTED_WDK_DRIVERS[@]}/${#EXPECTED_WDK_DRIVERS[@]} signed driver bundles (${EXPECTED_WDK_DRIVERS[*]})."
elif [[ "$ALLOW_MISSING_DRIVERS" -eq 1 ]]; then
    log "Warning: wdk-signed directory not found; continuing without embedded drivers (--allow-missing-drivers)."
else
    die "Signed WDK drivers directory not found (checked $TARGET_VOLUME/drivers-build/wdk-signed). Mount $TARGET_VOLUME or pass --wdk-signed <dir> (or --allow-missing-drivers)."
fi

# Temporary working area cleaned up automatically on exit
WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/asiwin-dmg-build.XXXXXX")"
cleanup() {
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

# ---------------------------------------------------------------------------
# 1. Optional test suite & arm64 Release build
# ---------------------------------------------------------------------------
if [[ "$SKIP_TESTS" -eq 0 ]]; then
    log "Running SwiftPM test suite..."
    swift test --package-path "$INSTALLER_DIR"
else
    log "Skipping 'swift test' (--skip-tests)."
fi

log "Building $EXECUTABLE_NAME and AsiWinUsbSetup (release, arm64)..."
swift build --package-path "$INSTALLER_DIR" -c release --arch arm64

BIN_DIR="$(swift build --package-path "$INSTALLER_DIR" -c release --arch arm64 --show-bin-path)"
BUILT_BINARY="$BIN_DIR/$EXECUTABLE_NAME"
BUILT_USB_BINARY="$BIN_DIR/AsiWinUsbSetup"
[[ -x "$BUILT_BINARY" ]] || die "Compiled executable not found at $BUILT_BINARY"
[[ -x "$BUILT_USB_BINARY" ]] || die "Compiled USB setup executable not found at $BUILT_USB_BINARY"

# ---------------------------------------------------------------------------
# 2. Generate AppIcon.icns
# ---------------------------------------------------------------------------
ICON_ICNS="$WORK_DIR/AppIcon.icns"
log "Generating macOS squircle AppIcon.icns..."
swift "$ICON_SCRIPT" "$ICON_ICNS"
[[ -s "$ICON_ICNS" ]] || die "AppIcon.icns generation produced an empty file."

# ---------------------------------------------------------------------------
# 3. Assemble clean AsiWin Installer.app bundle
# ---------------------------------------------------------------------------
log "Assembling $APP_BUNDLE..."
mkdir -p "$DIST_DIR"
rm -rf "$APP_BUNDLE"

CONTENTS_DIR="$APP_BUNDLE/Contents"
MACOS_DIR="$CONTENTS_DIR/MacOS"
RESOURCES_DIR="$CONTENTS_DIR/Resources"
HELPERS_DIR="$RESOURCES_DIR/helpers"

mkdir -p "$MACOS_DIR" "$RESOURCES_DIR" "$HELPERS_DIR"

cp "$BUILT_BINARY" "$MACOS_DIR/$EXECUTABLE_NAME"
chmod 755 "$MACOS_DIR/$EXECUTABLE_NAME"

cp "$INFO_PLIST_SRC" "$CONTENTS_DIR/Info.plist"
plutil -lint "$CONTENTS_DIR/Info.plist" >/dev/null
printf 'APPL????' > "$CONTENTS_DIR/PkgInfo"

cp "$ICON_ICNS" "$RESOURCES_DIR/AppIcon.icns"

# Bundle read-only bring-up helpers + native zero-dependency QCOW2->RAW converter inside .app
BUNDLED_HELPER_NAMES=()
HELPER_SRC="$REPO_ROOT/bringup/m2_extract_and_stage.py"
if [[ -f "$HELPER_SRC" ]]; then
    cp "$HELPER_SRC" "$HELPERS_DIR/m2_extract_and_stage.py"
    chmod 755 "$HELPERS_DIR/m2_extract_and_stage.py"
    BUNDLED_HELPER_NAMES+=("m2_extract_and_stage.py")
    log "Bundled helper: Contents/Resources/helpers/m2_extract_and_stage.py"
else
    log "Note: $HELPER_SRC not found; skipping m2_extract_and_stage.py helper bundle."
fi

BOOT_GUARD_SRC="$REPO_ROOT/tools/wdk_build/harden_windows_update.ps1"
if [[ -f "$BOOT_GUARD_SRC" ]]; then
    cp "$BOOT_GUARD_SRC" "$HELPERS_DIR/harden_windows_update.ps1"
    chmod 644 "$HELPERS_DIR/harden_windows_update.ps1"
    BUNDLED_HELPER_NAMES+=("harden_windows_update.ps1")
    log "Bundled helper: Contents/Resources/helpers/harden_windows_update.ps1"
fi

PACK_BOOT_SRC="$REPO_ROOT/hypervisor/pack_boot_bin.py"
if [[ -f "$PACK_BOOT_SRC" ]]; then
    cp "$PACK_BOOT_SRC" "$HELPERS_DIR/pack_boot_bin.py"
    chmod 755 "$HELPERS_DIR/pack_boot_bin.py"
    BUNDLED_HELPER_NAMES+=("pack_boot_bin.py")
    log "Bundled helper: Contents/Resources/helpers/pack_boot_bin.py"
fi

QCOW2_HELPER_SRC="$INSTALLER_DIR/helpers/asiwin_qcow2_raw.c"
QCOW2_HELPER_BIN="$HELPERS_DIR/asiwin-qcow2-raw"
[[ -f "$QCOW2_HELPER_SRC" ]] || die "Missing native QCOW2 converter source at $QCOW2_HELPER_SRC"
log "Compiling zero-dependency native arm64 helper asiwin-qcow2-raw..."
clang -O3 -arch arm64 -Wall -Wextra -Werror -mmacosx-version-min=14.0 \
    -o "$QCOW2_HELPER_BIN" "$QCOW2_HELPER_SRC" -lz
chmod 755 "$QCOW2_HELPER_BIN"

# Strictly enforce zero Homebrew / non-system dylib dependencies
NON_SYSTEM_DEPS="$(otool -L "$QCOW2_HELPER_BIN" | tail -n +2 | awk '{print $1}' | grep -Ev '^/usr/lib/(libz\.1|libSystem\.B)\.dylib$' || true)"
if [[ -n "$NON_SYSTEM_DEPS" ]]; then
    die "asiwin-qcow2-raw linked against non-system libraries: $NON_SYSTEM_DEPS"
fi
BUNDLED_HELPER_NAMES+=("asiwin-qcow2-raw")
log "Bundled helper: Contents/Resources/helpers/asiwin-qcow2-raw ($(stat -f%z "$QCOW2_HELPER_BIN") bytes, system libz only)"

# Embed all 10 validated signed ARM64 WDK driver bundles (+ AppleMediaMft.dll, Vulkan ICD, AsiWinAgent, cert & manifest)
BUNDLED_DRIVERS_JSON="[]"
BUNDLED_DRIVER_COUNT=0
BUNDLED_DRIVERS_LABEL="none"
BUNDLED_WDDM="false"
BUNDLED_BOREALIS_UMDS_JSON="[]"
if [[ -n "$WDK_SIGNED_SRC" ]]; then
    WDK_SIGNED_DST="$RESOURCES_DIR/wdk-signed"
    mkdir -p "$WDK_SIGNED_DST"
    ditto --norsrc "$WDK_SIGNED_SRC" "$WDK_SIGNED_DST"
    find "$WDK_SIGNED_DST" \( -name '.DS_Store' -o -name '._*' \) -delete
    # Refresh bundled asiwin_diag.exe from canonical tools/winpe_diag/ build when available
    if [[ -f "$REPO_ROOT/tools/winpe_diag/asiwin_diag.exe" ]]; then
        cp -f "$REPO_ROOT/tools/winpe_diag/asiwin_diag.exe" "$WDK_SIGNED_DST/asiwin_diag.exe"
    fi
    validate_wdk_signed_dir "$WDK_SIGNED_DST"
    BUNDLED_DRIVER_COUNT="${#EXPECTED_WDK_DRIVERS[@]}"
    BUNDLED_DRIVERS_LABEL="${EXPECTED_WDK_DRIVERS[*]}"
    BUNDLED_DRIVERS_JSON="["
    for idx in "${!EXPECTED_WDK_DRIVERS[@]}"; do
        if [[ "$idx" -gt 0 ]]; then
            BUNDLED_DRIVERS_JSON+=","
        fi
        BUNDLED_DRIVERS_JSON+="\"${EXPECTED_WDK_DRIVERS[$idx]}\""
    done
    BUNDLED_DRIVERS_JSON+="]"
    log "Bundled ${BUNDLED_DRIVER_COUNT}/${BUNDLED_DRIVER_COUNT} signed ARM64 WDK drivers into Contents/Resources/wdk-signed/ ($BUNDLED_DRIVERS_LABEL)"
fi

# Optionally embed Borealis AppleAgxWddm (.sys/.inf/.cat/ICDs + signed Mesa companion DLLs — excluding .obj/.map build artifacts)
if [[ -n "$WDDM_SRC" && -f "$WDDM_SRC/AppleAgxWddm.sys" && -f "$WDDM_SRC/AppleAgxWddm.inf" ]]; then
    WDDM_DST="$RESOURCES_DIR/AppleAgxWddm"
    mkdir -p "$WDDM_DST"
    for f in AppleAgxWddm.sys AppleAgxWddm.inf appleagxwddm.cat AppleAgxWddm.cat \
             asahi_d3dkmt_icd.json asahi_d3dkmt_icd_ec.json \
             AuroraD3D11.dll AuroraD3D11_arm64.dll AuroraD3D11_ec.dll \
             AuroraD3D12.dll AuroraD3D12_arm64.dll AuroraD3D12_ec.dll \
             vulkan_asahi.dll vulkan_asahi_ec.dll; do
        if [[ -f "$WDDM_SRC/$f" ]]; then
            cp -f "$WDDM_SRC/$f" "$WDDM_DST/$f"
        fi
    done
    BUNDLED_WDDM="true"
    log "Bundled optional Borealis WDDM 3D driver into Contents/Resources/AppleAgxWddm/ (from $WDDM_SRC)"
fi

# Optionally embed Borealis UMDs (M4 AuroraD3D11*/AuroraD3D12*/vulkan_asahi* + legacy M2 Triton/dxvk + ICD JSONs)
BOREALIS_UMD_NAMES=()
if [[ -n "$BOREALIS_UMD_SRC" && -d "$BOREALIS_UMD_SRC" ]]; then
    UMD_DST="$RESOURCES_DIR/borealis-umd"
    mkdir -p "$UMD_DST"
    for pat in "AuroraD3D11.dll" "AuroraD3D11_arm64.dll" "AuroraD3D11_ec.dll" "AuroraD3D11Triton.dll" \
               "AuroraD3D12.dll" "AuroraD3D12_arm64.dll" "AuroraD3D12_ec.dll" \
               "vulkan_asahi.dll" "vulkan_asahi_ec.dll" \
               "dxvk_d3d11.dll" "dxvk_dxgi.dll" \
               "asahi_d3dkmt_icd.json" "asahi_d3dkmt_icd_ec.json"; do
        if [[ -f "$BOREALIS_UMD_SRC/$pat" ]]; then
            cp -f "$BOREALIS_UMD_SRC/$pat" "$UMD_DST/$pat"
            BOREALIS_UMD_NAMES+=("$pat")
        fi
    done
    if [[ "${#BOREALIS_UMD_NAMES[@]}" -gt 0 ]]; then
        BUNDLED_BOREALIS_UMDS_JSON="["
        for idx in "${!BOREALIS_UMD_NAMES[@]}"; do
            if [[ "$idx" -gt 0 ]]; then
                BUNDLED_BOREALIS_UMDS_JSON+=","
            fi
            BUNDLED_BOREALIS_UMDS_JSON+="\"${BOREALIS_UMD_NAMES[$idx]}\""
        done
        BUNDLED_BOREALIS_UMDS_JSON+="]"
        log "Bundled ${#BOREALIS_UMD_NAMES[@]} Borealis UMD artifacts into Contents/Resources/borealis-umd/ (${BOREALIS_UMD_NAMES[*]})"
    fi
fi

BUNDLED_HELPERS_JSON="["
for idx in "${!BUNDLED_HELPER_NAMES[@]}"; do
    if [[ "$idx" -gt 0 ]]; then
        BUNDLED_HELPERS_JSON+=","
    fi
    BUNDLED_HELPERS_JSON+="\"${BUNDLED_HELPER_NAMES[$idx]}\""
done
BUNDLED_HELPERS_JSON+="]"

# Collect build metadata for Contents/Resources/AsiWinMeta.json
BUILD_TIMESTAMP_UTC="$(date -u +"%Y-%m-%dT%H:%M:%SZ")"
BUNDLE_SHORT_VERSION="$(/usr/libexec/PlistBuddy -c "Print :CFBundleShortVersionString" "$CONTENTS_DIR/Info.plist" 2>/dev/null || echo "1.0.0-dev")"
BUNDLE_VERSION="$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$CONTENTS_DIR/Info.plist" 2>/dev/null || echo "1.0.0-dev.1")"
BUNDLE_ID="$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$CONTENTS_DIR/Info.plist" 2>/dev/null || echo "dev.asiwin.installer")"

GIT_REF="nogit"
GIT_DIRTY="false"
if command -v git >/dev/null 2>&1 && git -C "$REPO_ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    GIT_REF="$(git -C "$REPO_ROOT" describe --tags --always --dirty 2>/dev/null || git -C "$REPO_ROOT" rev-parse --short HEAD 2>/dev/null || echo "nogit")"
    if [[ -n "$(git -C "$REPO_ROOT" status --porcelain 2>/dev/null || true)" ]]; then
        GIT_DIRTY="true"
    fi
fi

# Escape JSON strings safely via python3 if available, else fallback to clean sed escaping
META_JSON_PATH="$RESOURCES_DIR/AsiWinMeta.json"
if command -v python3 >/dev/null 2>&1; then
    python3 - "$META_JSON_PATH" "$BUNDLE_ID" "$BUNDLE_SHORT_VERSION" "$BUNDLE_VERSION" \
        "$BUILD_TIMESTAMP_UTC" "$GIT_REF" "$GIT_DIRTY" "$TARGET_SOC" "$BUNDLED_HELPERS_JSON" \
        "$BUNDLED_DRIVERS_JSON" "$BUNDLED_DRIVER_COUNT" "$BUNDLED_WDDM" "$BUNDLED_BOREALIS_UMDS_JSON" <<'PYEOF'
import json
import sys

(
    out_path,
    bundle_id,
    short_ver,
    build_ver,
    ts_utc,
    git_ref,
    git_dirty,
    target_soc,
    helpers_json,
    drivers_json,
    driver_count,
    bundled_wddm,
    borealis_umds_json,
) = sys.argv[1:]
meta = {
    "product": "AsiWin Installer",
    "bundleIdentifier": bundle_id,
    "shortVersion": short_ver,
    "buildVersion": build_ver,
    "builtAtUTC": ts_utc,
    "gitTagOrCommit": git_ref,
    "gitDirty": git_dirty.lower() == "true",
    "architecture": "arm64",
    "targetSoC": target_soc,
    "supportedSoCs": ["t8112", "t8132", "t6040", "t6041"],
    "devTraceMode": True,
    "bundledHelpers": json.loads(helpers_json),
    "bundledDrivers": json.loads(drivers_json),
    "bundledDriverCount": int(driver_count),
    "bundledAppleAgxWddm": bundled_wddm.lower() == "true",
    "bundledBorealisUmds": json.loads(borealis_umds_json),
}
with open(out_path, "w", encoding="utf-8") as fh:
    json.dump(meta, fh, indent=2, ensure_ascii=False)
    fh.write("\n")
PYEOF
else
    cat > "$META_JSON_PATH" <<EOF
{
  "product": "AsiWin Installer",
  "bundleIdentifier": "$BUNDLE_ID",
  "shortVersion": "$BUNDLE_SHORT_VERSION",
  "buildVersion": "$BUNDLE_VERSION",
  "builtAtUTC": "$BUILD_TIMESTAMP_UTC",
  "gitTagOrCommit": "$GIT_REF",
  "gitDirty": $GIT_DIRTY,
  "architecture": "arm64",
  "targetSoC": "$TARGET_SOC",
  "supportedSoCs": ["t8112", "t8132", "t6040", "t6041"],
  "devTraceMode": true,
  "bundledHelpers": $BUNDLED_HELPERS_JSON,
  "bundledDrivers": $BUNDLED_DRIVERS_JSON,
  "bundledDriverCount": $BUNDLED_DRIVER_COUNT,
  "bundledAppleAgxWddm": $BUNDLED_WDDM,
  "bundledBorealisUmds": $BUNDLED_BOREALIS_UMDS_JSON
}
EOF
fi

# ---------------------------------------------------------------------------
# 4. Strip quarantine, ad-hoc codesign & strictly verify
# ---------------------------------------------------------------------------
log "Stripping extended attributes and quarantine flags..."
xattr -cr "$APP_BUNDLE"

log "Ad-hoc signing embedded helper binary and $APP_BUNDLE..."
if codesign --force --sign - --options runtime "$QCOW2_HELPER_BIN" 2>/dev/null && \
   codesign --force --deep --sign - --options runtime "$APP_BUNDLE" 2>/dev/null; then
    log "Signed ad-hoc with Hardened Runtime (--options runtime)."
else
    log "Hardened Runtime ad-hoc signing unavailable; falling back to standard ad-hoc signing."
    codesign --force --sign - "$QCOW2_HELPER_BIN"
    codesign --force --deep --sign - "$APP_BUNDLE"
fi

log "Verifying code signature..."
codesign --verify --deep --strict --verbose=2 "$APP_BUNDLE"

# ---------------------------------------------------------------------------
# 4b. Assemble & sign companion AsiWin USB Setup.app (direct Mac-to-Mac USB-C setup)
# ---------------------------------------------------------------------------
USB_APP_NAME="AsiWin USB Setup.app"
USB_APP_BUNDLE="$DIST_DIR/$USB_APP_NAME"
USB_INFO_PLIST_SRC="$INSTALLER_DIR/Resources/UsbSetupInfo.plist"
if [[ -f "$USB_INFO_PLIST_SRC" && -x "$BUILT_USB_BINARY" ]]; then
    log "Assembling companion $USB_APP_BUNDLE..."
    rm -rf "$USB_APP_BUNDLE"
    mkdir -p "$USB_APP_BUNDLE/Contents/MacOS" "$USB_APP_BUNDLE/Contents/Resources/helpers"
    cp "$BUILT_USB_BINARY" "$USB_APP_BUNDLE/Contents/MacOS/AsiWinUsbSetup"
    chmod 755 "$USB_APP_BUNDLE/Contents/MacOS/AsiWinUsbSetup"
    cp "$USB_INFO_PLIST_SRC" "$USB_APP_BUNDLE/Contents/Info.plist"
    plutil -lint "$USB_APP_BUNDLE/Contents/Info.plist" >/dev/null
    printf 'APPL????' > "$USB_APP_BUNDLE/Contents/PkgInfo"
    cp "$ICON_ICNS" "$USB_APP_BUNDLE/Contents/Resources/AppIcon.icns"
    cp "$QCOW2_HELPER_BIN" "$USB_APP_BUNDLE/Contents/Resources/helpers/asiwin-qcow2-raw"
    chmod 755 "$USB_APP_BUNDLE/Contents/Resources/helpers/asiwin-qcow2-raw"
    xattr -cr "$USB_APP_BUNDLE"
    if codesign --force --sign - --options runtime "$USB_APP_BUNDLE/Contents/Resources/helpers/asiwin-qcow2-raw" 2>/dev/null && \
       codesign --force --deep --sign - --options runtime "$USB_APP_BUNDLE" 2>/dev/null; then
        log "Signed $USB_APP_NAME ad-hoc with Hardened Runtime."
    else
        codesign --force --sign - "$USB_APP_BUNDLE/Contents/Resources/helpers/asiwin-qcow2-raw"
        codesign --force --deep --sign - "$USB_APP_BUNDLE"
    fi
    codesign --verify --deep --strict --verbose=2 "$USB_APP_BUNDLE"
fi

# ---------------------------------------------------------------------------
# 5. Build compressed UDZO macOS disk image
# ---------------------------------------------------------------------------
DMG_STAGE="$WORK_DIR/dmg-stage"
mkdir -p "$DMG_STAGE"

log "Preparing DMG staging folder..."
ditto "$APP_BUNDLE" "$DMG_STAGE/$APP_NAME"
ln -s /Applications "$DMG_STAGE/Applications"

cat > "$DMG_STAGE/ПРОЧТИ_МЕНЯ.txt" <<'EOF'
AsiWin Installer (Dev) — Быстрый старт на Apple Silicon (M2 / M4)
=================================================================

Требования:
  - Apple Silicon (arm64: M2 T8112, M4 T8132, M4 Pro T6040, M4 Max T6041),
    macOS 14 Sonoma / 15 Sequoia / 26+ (Tahoe/27+).
  - На macOS 26+ пустые (hollow) APFS-стабы заблокированы (избегает паники
    'bsd_init: rootvp not authenticated'): используйте реальную минимальную
    2-ю копию macOS в отдельном APFS-контейнере.

Установка и запуск:
  1. Перетащите «AsiWin Installer.app» в папку «Applications» (Программы)
     или запустите приложение прямо с образа.
  2. Поскольку это Dev-сборка с локальной ad-hoc подписью, при первом запуске
     macOS Gatekeeper может заблокировать открытие. В этом случае выполните:
       - ПКМ по приложению -> «Открыть», либо в Терминале:
         xattr -dr com.apple.quarantine "/Applications/AsiWin Installer.app"

Комплект драйверов:
  - Все 10 подписанных WDK-драйверов ARM64 (AppleAgx, AppleAne, AppleAns,
    AppleAudio, AppleBt, AppleCamera, AppleInput, AppleMedia + AppleMediaMft.dll,
    ApplePower, AppleWlanBt), опциональный WDDM 3D AppleAgxWddm и Borealis UMDs.

Безопасность (Dry-Run vs Live):
  - По умолчанию активен безопасный режим Dry-Run (только диагностика и
    симуляция без модификации дисков).
  - Переключение в Live-режим требует явного подтверждения и защищает
    системные контейнеры macOS/APFS (Macintosh HD остаётся на Full Security).

Отладка и трассировка:
  - Нажмите Cmd+Opt+D (⌘⌥D) внутри приложения, чтобы открыть консоль
    разработчика (Dev Trace Console).
  - Экспортируйте логи в форматах .json и .log через панель трассировки
    для анализа и прикрепления к отчётам bring-up.
EOF

# Set custom volume icon
cp "$ICON_ICNS" "$DMG_STAGE/.VolumeIcon.icns"
if command -v SetFile >/dev/null 2>&1; then
    SetFile -a V "$DMG_STAGE/.VolumeIcon.icns" 2>/dev/null || true
    SetFile -a C "$DMG_STAGE" 2>/dev/null || true
fi

rm -f "$DMG_PATH"
log "Creating compressed UDZO DMG at $DMG_PATH..."
hdiutil create \
    -volname "$VOL_NAME" \
    -srcfolder "$DMG_STAGE" \
    -ov \
    -format UDZO \
    "$DMG_PATH"

log "Verifying DMG integrity..."
hdiutil verify "$DMG_PATH"

# ---------------------------------------------------------------------------
# 6. Print exact sizes & SHA-256 digests
# ---------------------------------------------------------------------------
APP_BIN_PATH="$APP_BUNDLE/Contents/MacOS/$EXECUTABLE_NAME"
APP_BIN_BYTES="$(stat -f%z "$APP_BIN_PATH")"
APP_BIN_HUMAN="$(du -sh "$APP_BUNDLE" | awk '{print $1}')"
APP_BIN_SHA256="$(shasum -a 256 "$APP_BIN_PATH" | awk '{print $1}')"

DMG_BYTES="$(stat -f%z "$DMG_PATH")"
DMG_HUMAN="$(du -sh "$DMG_PATH" | awk '{print $1}')"
DMG_SHA256="$(shasum -a 256 "$DMG_PATH" | awk '{print $1}')"

echo ""
echo "========================================================================"
echo " AsiWin Installer Build & Packaging Summary"
echo "========================================================================"
echo " App Bundle : $APP_BUNDLE ($APP_BIN_HUMAN total)"
echo " Binary     : $APP_BIN_PATH ($APP_BIN_BYTES bytes)"
echo " Binary SHA : $APP_BIN_SHA256"
echo " Drivers    : $BUNDLED_DRIVER_COUNT/${#EXPECTED_WDK_DRIVERS[@]} signed ARM64 WDK bundles ($BUNDLED_DRIVERS_LABEL)"
echo " WDDM / UMD : AppleAgxWddm=$BUNDLED_WDDM | Borealis UMDs=${#BOREALIS_UMD_NAMES[@]}"
echo "------------------------------------------------------------------------"
echo " DMG Image  : $DMG_PATH ($DMG_HUMAN, $DMG_BYTES bytes)"
echo " DMG SHA256 : $DMG_SHA256"
echo "========================================================================"

# ---------------------------------------------------------------------------
# 7. Auto-copy DMG to /Volumes/w11-dev/dist/ when mounted
# ---------------------------------------------------------------------------
if [[ "$COPY_TO_VOLUME" -eq 1 && -d "$TARGET_VOLUME" ]]; then
    TARGET_DIST="$TARGET_VOLUME/dist"
    TARGET_DMG="$TARGET_DIST/$DMG_NAME"
    log "Detected mounted volume $TARGET_VOLUME — copying DMG to $TARGET_DMG..."
    mkdir -p "$TARGET_DIST"
    cp -f "$DMG_PATH" "$TARGET_DMG"
    COPIED_SHA256="$(shasum -a 256 "$TARGET_DMG" | awk '{print $1}')"
    if [[ "$COPIED_SHA256" != "$DMG_SHA256" ]]; then
        die "SHA-256 mismatch after copying DMG to $TARGET_DMG!"
    fi
    log "Verified copy on $TARGET_DMG (SHA-256 matches)."
else
    log "Volume $TARGET_VOLUME not mounted (or copy disabled); DMG remains in $DIST_DIR."
fi

log "Done."
