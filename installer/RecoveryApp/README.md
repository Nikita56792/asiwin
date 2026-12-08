# AsiWin Recovery (`AsiWin Recovery.app`)

100% original, MIT-licensed, native macOS **AppKit** GUI application designed to auto-launch inside Apple Silicon paired One True RecoveryOS (**1TR**) via `.IAPhysicalMedia`, completing AsiWin / Windows 11 Stage 1 boot enrollment without requiring Terminal commands.

## RecoveryOS Compatibility Guarantees

- **Zero forbidden frameworks:** Links **only** `AppKit`, `Foundation`, and `libSystem` (`CommonCrypto` for streaming `CC_SHA256`, POSIX `openpty` for controlling TTY). **Zero** `SwiftUI`, `Combine`, `CryptoKit`, or `CryptoTokenKit`.
- **Target:** `arm64-apple-macos13.0`.
- **Localized Springboard metadata:** `Contents/Info.plist` (`org.asiwin.recovery`, `AsiWinRecovery`) + `Contents/Resources/en.lproj/InfoPlist.strings` (`CFBundleDisplayName = "AsiWin Recovery"`).
- **Dynamic volume discovery:** Resolves its target APFS System volume at runtime from `Bundle.main.bundleURL` (no hardcoded `/Volumes/...` paths) and reads `<volume>/AsiWinRecovery/install-config.json`.

## Fail-Closed Safety Gates

1. **Gate 1 (1TR + Root):** Refuses to run live unless `/System/Installation/CDIS` exists and `geteuid() == 0`.
2. **Gate 2 (Volume & macOS Protection):** Verifies `diskutil info -plist <volume>` `VolumeUUID` and `APFSVolumeGroupID` match `install-config.json` and strictly refuses if `groupUUID` matches `protectedMacOSGroupUUID` or a protected macOS volume name (`Macintosh HD`).
3. **Gate 3 (Paired 1TR Check):** Verifies `bputil -d -v <groupUUID>` reports `one true recoveryOS` and does **not** report `Not Paired`.
4. **Gate 4 (Payload SHA-256):** Verifies Stage 1 payload SHA-256 via `CommonCrypto` `CC_SHA256` before any mutation.
5. **Gate 5 (Remount RW):** Remounts the target System volume read-write via `/sbin/mount -u -w <volume>`.
6. **Step A (`bputil`):** Configures Permissive Security + disabled Kernel CTRR (`bputil -nc -v <groupUUID>`) with PTY fallback, then re-verifies `Permissive` and `Kernel CTRR Status: Disabled`.
7. **Step B (`kmutil`):**
   - `macho` mode (M4/M5/M6): Uses verified pre-expanded Mach-O or expands `__TEXT_EXEC` sparsely in pure Swift (`slot + (2 MiB - 16 KiB) + window`), verifies `kcbz == 0` via `kmutil inspect -z -B <path> --show-mach-boot-properties`, then enrolls via `kmutil configure-boot -c <path> --compress -v <volume>`.
   - `raw` mode (M1–M3): Enrolls via `kmutil configure-boot -c <path> --raw --entry-point 2048 --lowest-virtual-address 0 -v <volume>`.
8. **Step C (Finalize):** Disables `.IAPhysicalMedia` (`IAPhysicalMedia-disabled.plist`), restores `SystemVersion.plist` if disabled, runs best-effort `bless --mount <volume> --setBoot --nextonly`, and prompts to reboot via `/sbin/reboot`.

## Building

```bash
./installer/RecoveryApp/build_recovery_app.sh
```

By default, builds into `/Volumes/w11-dev/m4-stage/AsiWin Recovery.app` (or pass a custom `.app` destination path as `$1`).

## Testing on macOS (Safe, Zero Disk Mutations)

```bash
# Help
"/Volumes/w11-dev/m4-stage/AsiWin Recovery.app/Contents/MacOS/AsiWinRecovery" --help

# Validate an install-config.json
"/Volumes/w11-dev/m4-stage/AsiWin Recovery.app/Contents/MacOS/AsiWinRecovery" --check-config /path/to/install-config.json

# Launch GUI in safe preview simulation mode
"/Volumes/w11-dev/m4-stage/AsiWin Recovery.app/Contents/MacOS/AsiWinRecovery" --preview
```
