#!/usr/bin/env bash
# run_tests.sh - Compile and run AsiWin Recovery Swift unit & controlling-PTY tests.
# SPDX-License-Identifier: MIT

set -euo pipefail

TESTS_DIR="$(cd "$(dirname "$0")" && pwd)"
APP_DIR="$(cd "$TESTS_DIR/.." && pwd)"
SDK_PATH="$(xcrun --sdk macosx --show-sdk-path)"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/asiwin-recovery-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

xcrun clang \
    -arch arm64 \
    -mmacosx-version-min=13.0 \
    -isysroot "$SDK_PATH" \
    -O2 -Wall -Wextra -Werror \
    -c "$APP_DIR/Sources/PTYSupport.c" \
    -o "$TMP_DIR/PTYSupport.o"

xcrun swiftc \
    -target arm64-apple-macos13.0 \
    -sdk "$SDK_PATH" \
    -import-objc-header "$APP_DIR/Sources/PTYSupport.h" \
    -framework Foundation \
    "$TMP_DIR/PTYSupport.o" \
    "$APP_DIR/Sources/Models.swift" \
    "$APP_DIR/Sources/PTYProcessRunner.swift" \
    "$TESTS_DIR/PTYAndLaunchTests.swift" \
    -o "$TMP_DIR/recovery_tests"

"$TMP_DIR/recovery_tests"
