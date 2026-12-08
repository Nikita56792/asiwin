#!/usr/bin/env bash
# build_recovery_app.sh - Reproducible build & verification for AsiWin Recovery.app
# Target: arm64-apple-macos13.0, pure AppKit/Foundation/CommonCrypto (ZERO SwiftUI/Combine/CryptoKit/CryptoTokenKit)
# SPDX-License-Identifier: MIT

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ICON_SRC="$REPO_ROOT/tools/boot_entry/Windows11VolumeIcon.icns"

if [ $# -ge 1 ]; then
    APP_BUNDLE="$1"
elif [ -d "/Volumes/w11-dev/m4-stage" ]; then
    APP_BUNDLE="/Volumes/w11-dev/m4-stage/AsiWin Recovery.app"
else
    APP_BUNDLE="$SCRIPT_DIR/build/AsiWin Recovery.app"
fi

TARGET_TRIPLE="arm64-apple-macos13.0"
SDK_PATH="$(xcrun --sdk macosx --show-sdk-path)"
TMP_BUILD="$(mktemp -d "${TMPDIR:-/tmp}/asiwin-recovery-build.XXXXXX")"
trap 'rm -rf "$TMP_BUILD"' EXIT

echo "========================================================================"
echo " Building AsiWin Recovery.app"
echo "========================================================================"
echo "  Source dir  : $SCRIPT_DIR"
echo "  Output app  : $APP_BUNDLE"
echo "  Target      : $TARGET_TRIPLE"
echo "  SDK         : $SDK_PATH"
echo "  Icon source : $ICON_SRC"

if [ ! -f "$ICON_SRC" ]; then
    echo "[ERROR] Missing icon asset: $ICON_SRC" >&2
    exit 1
fi

# 1. Compile async-signal-safe POSIX PTY C helper
echo "[1/6] Compiling PTYSupport.c (arm64, macOS 13.0)..."
xcrun clang \
    -arch arm64 \
    -mmacosx-version-min=13.0 \
    -isysroot "$SDK_PATH" \
    -O2 -Wall -Wextra -Werror \
    -c "$SCRIPT_DIR/Sources/PTYSupport.c" \
    -o "$TMP_BUILD/PTYSupport.o"

# 2. Compile Swift sources directly with swiftc (pure AppKit + Foundation + CommonCrypto)
echo "[2/6] Compiling Swift sources with swiftc ($TARGET_TRIPLE)..."
SWIFT_FILES=(
    "$SCRIPT_DIR/Sources/Models.swift"
    "$SCRIPT_DIR/Sources/CryptoUtils.swift"
    "$SCRIPT_DIR/Sources/MachOExpander.swift"
    "$SCRIPT_DIR/Sources/PTYProcessRunner.swift"
    "$SCRIPT_DIR/Sources/RecoveryActions.swift"
    "$SCRIPT_DIR/Sources/MainWindowController.swift"
    "$SCRIPT_DIR/Sources/main.swift"
)

xcrun swiftc \
    -target "$TARGET_TRIPLE" \
    -sdk "$SDK_PATH" \
    -O \
    -import-objc-header "$SCRIPT_DIR/Sources/PTYSupport.h" \
    -framework AppKit \
    -framework Foundation \
    "$TMP_BUILD/PTYSupport.o" \
    "${SWIFT_FILES[@]}" \
    -o "$TMP_BUILD/AsiWinRecovery"

# 3. Assemble clean .app bundle atomically
echo "[3/6] Assembling AsiWin Recovery.app bundle..."
STAGE_APP="$TMP_BUILD/AsiWin Recovery.app"
mkdir -p \
    "$STAGE_APP/Contents/MacOS" \
    "$STAGE_APP/Contents/Resources/en.lproj" \
    "$STAGE_APP/Contents/Resources/ru.lproj"

cp "$TMP_BUILD/AsiWinRecovery" "$STAGE_APP/Contents/MacOS/AsiWinRecovery"
chmod 0755 "$STAGE_APP/Contents/MacOS/AsiWinRecovery"

cp "$SCRIPT_DIR/Resources/Info.plist" "$STAGE_APP/Contents/Info.plist"
cp "$SCRIPT_DIR/Resources/en.lproj/InfoPlist.strings" "$STAGE_APP/Contents/Resources/en.lproj/InfoPlist.strings"
cp "$SCRIPT_DIR/Resources/ru.lproj/InfoPlist.strings" "$STAGE_APP/Contents/Resources/ru.lproj/InfoPlist.strings"
cp "$ICON_SRC" "$STAGE_APP/Contents/Resources/AppIcon.icns"

# Lint plist and strings files
plutil -lint "$STAGE_APP/Contents/Info.plist"
plutil -lint "$STAGE_APP/Contents/Resources/en.lproj/InfoPlist.strings"
plutil -lint "$STAGE_APP/Contents/Resources/ru.lproj/InfoPlist.strings"

# Strip extended attributes before signing
xattr -cr "$STAGE_APP" 2>/dev/null || true

# 4. Ad-hoc sign bundle
echo "[4/6] Ad-hoc signing AsiWin Recovery.app..."
codesign --force --deep --sign - "$STAGE_APP"

# Move staged bundle into destination
mkdir -p "$(dirname "$APP_BUNDLE")"
rm -rf "$APP_BUNDLE"
cp -R "$STAGE_APP" "$APP_BUNDLE"
xattr -cr "$APP_BUNDLE" 2>/dev/null || true
codesign --force --deep --sign - "$APP_BUNDLE"

# 5. Strict verification: codesign + otool -L + architecture + localized strings
echo "[5/6] Verifying signature, Mach-O architecture, and RecoveryOS framework constraints..."
codesign --verify --deep --strict --verbose=2 "$APP_BUNDLE"

BIN_PATH="$APP_BUNDLE/Contents/MacOS/AsiWinRecovery"
echo "--- file / arch ---"
file "$BIN_PATH"
ARCHS="$(lipo -archs "$BIN_PATH")"
if [ "$ARCHS" != "arm64" ]; then
    echo "[ERROR] Expected arm64 binary, got: $ARCHS" >&2
    exit 1
fi

echo "--- otool -L ---"
OTOOL_OUT="$(otool -L "$BIN_PATH")"
echo "$OTOOL_OUT"

if echo "$OTOOL_OUT" | grep -iE 'SwiftUI|Combine|CryptoKit|CryptoTokenKit'; then
    echo "[ERROR] FORBIDDEN FRAMEWORK DETECTED in otool -L! RecoveryOS compatibility violated." >&2
    exit 1
fi
echo "[OK] Zero forbidden frameworks (SwiftUI/Combine/CryptoKit/CryptoTokenKit)."

if ! grep -q 'CFBundleDisplayName' "$APP_BUNDLE/Contents/Resources/en.lproj/InfoPlist.strings"; then
    echo "[ERROR] Missing localized CFBundleDisplayName in en.lproj/InfoPlist.strings!" >&2
    exit 1
fi
echo "[OK] Localized en.lproj/InfoPlist.strings verified."

# 6. Smoke test CLI --help
echo "[6/6] Running --help smoke test..."
"$BIN_PATH" --help >/dev/null
echo "[OK] --help exited 0."

echo "========================================================================"
echo " SUCCESS: Built and verified $APP_BUNDLE"
echo "========================================================================"
