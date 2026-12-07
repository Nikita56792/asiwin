import Foundation

// MARK: - AsiWin APFS Stub OS Manager (Asahi-Style 2.5 GiB APFS Container for Apple 1TR kmutil)

public struct StubOSArtifacts: Equatable, Sendable {
    public let systemVersionPlistURL: URL
    public let platformSupportPlistURL: URL
    public let setup1TRScriptURL: URL
    public let bootBinDestinationURL: URL

    public init(
        systemVersionPlistURL: URL,
        platformSupportPlistURL: URL,
        setup1TRScriptURL: URL,
        bootBinDestinationURL: URL
    ) {
        self.systemVersionPlistURL = systemVersionPlistURL
        self.platformSupportPlistURL = platformSupportPlistURL
        self.setup1TRScriptURL = setup1TRScriptURL
        self.bootBinDestinationURL = bootBinDestinationURL
    }
}

public enum StubOSManager {
    public static let stubVolumeName = "AsiWin"
    public static let stubMountPoint = "/Volumes/AsiWin"
    public static let stubSizeBytes: UInt64 = 2_560 * 1_048_576 // 2.5 GiB (2560 MiB)
    public static let setup1TRScriptFileName = "setup_1tr.sh"
    public static let setup1TRCommandPath = "/Volumes/AsiWin/setup_1tr.sh"
    public static let kmutilEntryPoint = 2048
    public static let kmutilLowestVirtualAddress = 0

    // MARK: - 1TR kmutil Command & User Instruction

    /// Exact kmutil configure-boot command targeting the AsiWin APFS Stub OS volume.
    /// NEVER targets NTFS (`/Volumes/WIN11`) or `Macintosh HD` (keeping Macintosh HD on Full Security!).
    public static func renderKmutilConfigureBootCommand(
        bootBinName: String = "asiwin-t8112-boot.bin",
        stubMountPoint: String = StubOSManager.stubMountPoint
    ) -> String {
        let safeBin = URL(fileURLWithPath: bootBinName).lastPathComponent
        return "kmutil configure-boot -c \(stubMountPoint)/\(safeBin) --raw --entry-point \(kmutilEntryPoint) --lowest-virtual-address \(kmutilLowestVirtualAddress) -v \(stubMountPoint)"
    }

    /// Clear single-command instruction for the user in Apple 1TR Recovery Terminal.
    public static func oneCommand1TRInstruction() -> String {
        setup1TRCommandPath
    }

    // MARK: - Minimal macOS Stub OS Metadata Plists (Asahi-Style)

    public static func renderSystemVersionPlist(
        macOSVersion: String = "15.2",
        macOSBuild: String = "24C101",
        productName: String = "AsiWin (Windows 11)"
    ) throws -> String {
        let cleanVer = macOSVersion.isEmpty || macOSVersion == "unknown" ? "15.2" : macOSVersion
        let cleanBuild = macOSBuild.isEmpty || macOSBuild == "unknown" ? "24C101" : macOSBuild
        let dict: [String: Any] = [
            "ProductBuildVersion": cleanBuild,
            "ProductCopyright": "AsiWin Dual-Boot Stub OS (Macintosh HD remains on Full Security)",
            "ProductName": productName,
            "ProductUserVisibleVersion": cleanVer,
            "ProductVersion": cleanVer,
            "iOSSupportVersion": "18.0"
        ]
        let data = try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
        guard let xml = String(data: data, encoding: .utf8) else {
            throw NSError(domain: "AsiWinStubOS", code: 1, userInfo: [NSLocalizedDescriptionKey: "UTF-8 encode failed"])
        }
        return xml
    }

    public static func renderPlatformSupportPlist(
        supportedModels: [String] = ["Mac14,2", "Mac14,15", "Mac14,7", "Mac14,12"]
    ) throws -> String {
        var uniqueModels: [String] = []
        for m in supportedModels {
            let trimmed = m.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmed.isEmpty && !uniqueModels.contains(trimmed) {
                uniqueModels.append(trimmed)
            }
        }
        let dict: [String: Any] = [
            "SupportedBoardIds": ["J413AP", "J415AP", "J493AP", "J473AP"],
            "SupportedModelProperties": uniqueModels
        ]
        let data = try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
        guard let xml = String(data: data, encoding: .utf8) else {
            throw NSError(domain: "AsiWinStubOS", code: 2, userInfo: [NSLocalizedDescriptionKey: "UTF-8 encode failed"])
        }
        return xml
    }

    // MARK: - /Volumes/AsiWin/setup_1tr.sh Generator (Pure POSIX/Bash, Zero Python)

    public static func render1TRSetupScript(
        bootBinName: String = "asiwin-t8112-boot.bin",
        winFlagsHex: String = VendorFirmwareExtractor.defaultStandaloneWinFlagsHex,
        expectedBootBinSha256: String? = nil
    ) -> String {
        let safeBin = URL(fileURLWithPath: bootBinName).lastPathComponent
        let shaLine = expectedBootBinSha256 ?? ""
        return """
        #!/bin/bash
        set -euo pipefail

        # AsiWin 1-Command Apple 1TR Boot Policy Authorizer
        # Target: APFS Stub OS volume /Volumes/AsiWin (NEVER NTFS /Volumes/WIN11, NEVER Macintosh HD!)
        # Macintosh HD remains untouched on Apple Full Security.

        STUB_VOL="/Volumes/AsiWin"
        BOOT_BIN_NAME="\(safeBin)"
        BOOT_BIN="${STUB_VOL}/${BOOT_BIN_NAME}"
        EXPECTED_SHA256="\(shaLine)"
        WIN_FLAGS="\(winFlagsHex)"

        echo "========================================================================"
        echo " AsiWin 1TR Boot Authorization (Target: ${STUB_VOL})"
        echo " Macintosh HD stays on Full Security (untouched)"
        echo "========================================================================"

        if [[ "$STUB_VOL" == "/Volumes/WIN11" || "$STUB_VOL" == "/Volumes/Macintosh HD" ]]; then
            echo "[ERROR] SAFETY REFUSAL: kmutil must target APFS Stub OS /Volumes/AsiWin, never WIN11 or Macintosh HD." >&2
            exit 1
        fi

        if [[ ! -d "$STUB_VOL" ]]; then
            echo "[INFO] Mounting AsiWin APFS Stub OS volume..."
            /usr/sbin/diskutil mount "AsiWin" >/dev/null 2>&1 || true
        fi

        if [[ ! -d "$STUB_VOL" ]]; then
            echo "[ERROR] APFS Stub OS volume not mounted at ${STUB_VOL}." >&2
            echo "Run: diskutil list   and mount the 'AsiWin' APFS volume first." >&2
            exit 1
        fi

        if [[ ! -f "$BOOT_BIN" ]]; then
            echo "[ERROR] Missing ASIBOOT0 payload: ${BOOT_BIN}" >&2
            exit 1
        fi

        # Verify ASIBOOT0 magic exists in boot binary before invoking kmutil
        if ! /usr/bin/grep -a -q "ASIBOOT0" "$BOOT_BIN"; then
            echo "[ERROR] ${BOOT_BIN} does not contain valid ASIBOOT0 signature." >&2
            exit 1
        fi

        if [[ -n "$EXPECTED_SHA256" ]] && command -v shasum >/dev/null 2>&1; then
            ACTUAL_SHA256="$(/usr/bin/shasum -a 256 "$BOOT_BIN" | /usr/bin/awk '{print $1}')"
            if [[ "$ACTUAL_SHA256" != "$EXPECTED_SHA256" ]]; then
                echo "[ERROR] SHA-256 mismatch on ${BOOT_BIN}!" >&2
                echo "  expected: $EXPECTED_SHA256" >&2
                echo "  actual  : $ACTUAL_SHA256" >&2
                exit 1
            fi
            echo "[OK] Verified ASIBOOT0 SHA-256: ${ACTUAL_SHA256}"
        fi

        echo "[INFO] Configuring custom boot object on APFS Stub OS (${STUB_VOL}) [WIN_FLAGS=${WIN_FLAGS}]..."
        echo "[CMD]  kmutil configure-boot -c ${BOOT_BIN} --raw --entry-point \(kmutilEntryPoint) --lowest-virtual-address \(kmutilLowestVirtualAddress) -v ${STUB_VOL}"

        kmutil configure-boot -c "${BOOT_BIN}" --raw --entry-point \(kmutilEntryPoint) --lowest-virtual-address \(kmutilLowestVirtualAddress) -v "${STUB_VOL}"

        echo ""
        echo "========================================================================"
        echo " SUCCESS! AsiWin APFS Stub OS is authorized in Apple SEP/LocalPolicy."
        echo " Macintosh HD remains on Full Security."
        echo " Next step: type 'reboot' (Phase-2 WinPE will deploy Windows 11 automatically)."
        echo " To return to macOS anytime: hold the Power button -> select Macintosh HD."
        echo "========================================================================"
        """
    }

    // MARK: - Materialize Stub OS Files (Used in Live Staging & Unit Tests)

    public static func materializeStubOSFiles(
        at stubRoot: URL,
        bootBinName: String = "asiwin-t8112-boot.bin",
        macOSVersion: String = "15.2",
        macOSBuild: String = "24C101",
        supportedModels: [String] = ["Mac14,2", "Mac14,15"],
        winFlagsHex: String = VendorFirmwareExtractor.defaultStandaloneWinFlagsHex,
        expectedBootBinSha256: String? = nil
    ) throws -> StubOSArtifacts {
        let fm = FileManager.default
        let coreServicesDir = stubRoot
            .appendingPathComponent("System", isDirectory: true)
            .appendingPathComponent("Library", isDirectory: true)
            .appendingPathComponent("CoreServices", isDirectory: true)
        try fm.createDirectory(at: coreServicesDir, withIntermediateDirectories: true)

        let sysVerURL = coreServicesDir.appendingPathComponent("SystemVersion.plist")
        let platSupURL = coreServicesDir.appendingPathComponent("PlatformSupport.plist")
        let setupScriptURL = stubRoot.appendingPathComponent(setup1TRScriptFileName)
        let bootDestURL = stubRoot.appendingPathComponent(URL(fileURLWithPath: bootBinName).lastPathComponent)

        let sysVerXML = try renderSystemVersionPlist(macOSVersion: macOSVersion, macOSBuild: macOSBuild)
        let platSupXML = try renderPlatformSupportPlist(supportedModels: supportedModels)
        let setupScript = render1TRSetupScript(
            bootBinName: bootBinName,
            winFlagsHex: winFlagsHex,
            expectedBootBinSha256: expectedBootBinSha256
        )

        try sysVerXML.write(to: sysVerURL, atomically: true, encoding: .utf8)
        try platSupXML.write(to: platSupURL, atomically: true, encoding: .utf8)
        try setupScript.write(to: setupScriptURL, atomically: true, encoding: .utf8)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: setupScriptURL.path)

        return StubOSArtifacts(
            systemVersionPlistURL: sysVerURL,
            platformSupportPlistURL: platSupURL,
            setup1TRScriptURL: setupScriptURL,
            bootBinDestinationURL: bootDestURL
        )
    }

    // MARK: - Preboot Binding Helper Shell Function for Privileged Live Script

    /// Returns a self-contained bash function `asiwin_provision_apfs_stub` (zero python3)
    /// that binds Preboot/Recovery roles inside the newly created 2.5 GiB `AsiWin` APFS container
    /// (NEVER touching `Macintosh HD`'s container!), installs the minimal SystemVersion stub layout,
    /// copies `asiwin-t8112-boot.bin`, and writes executable `/Volumes/AsiWin/setup_1tr.sh`.
    public static func renderProvisioningShellFunction() -> String {
        #"""
        asiwin_provision_apfs_stub() {
          local stub_mount="$1"
          local meta_stub_dir="$2"
          local boot_bin_src="$3"
          local boot_bin_name="$4"
          local macos_apfs_store="$5"

          if [[ "$stub_mount" != "/Volumes/AsiWin" ]]; then
            echo "[STUB] SAFETY REFUSAL: stub mount must be /Volumes/AsiWin (got $stub_mount)." >&2
            return 1
          fi

          local stub_info stub_dev stub_parent_container stub_phys_store
          stub_info="$(/usr/sbin/diskutil info "$stub_mount" 2>/dev/null || true)"
          stub_dev="$(printf '%s\n' "$stub_info" | /usr/bin/awk -F':' '/Device Identifier:/ {sub(/^[ \t]+/, "", $2); print $2; exit}')"
          stub_parent_container="$(printf '%s\n' "$stub_info" | /usr/bin/awk -F':' '/APFS Container:/ {sub(/^[ \t]+/, "", $2); print $2; exit}')"
          stub_phys_store="$(printf '%s\n' "$stub_info" | /usr/bin/awk -F':' '/APFS Physical Store:/ {sub(/^[ \t]+/, "", $2); print $2; exit}')"

          if [[ -z "$stub_dev" || -z "$stub_parent_container" ]]; then
            echo "[STUB] Could not resolve AsiWin APFS container at $stub_mount." >&2
            return 1
          fi
          if [[ "$stub_phys_store" == "$macos_apfs_store" || "$stub_phys_store" == "disk0s2" ]]; then
            echo "[STUB] SAFETY REFUSAL: AsiWin physical store ($stub_phys_store) matches macOS APFS store ($macos_apfs_store)!" >&2
            return 1
          fi

          # Ensure Preboot (role B) and Recovery (role R) auxiliary volumes exist inside the AsiWin APFS container
          local container_list
          container_list="$(/usr/sbin/diskutil apfs list "$stub_parent_container" 2>/dev/null || true)"
          if ! printf '%s\n' "$container_list" | /usr/bin/grep -q "Role:.*Preboot"; then
            /usr/sbin/diskutil apfs addVolume "$stub_parent_container" APFS Preboot -role B >/dev/null 2>&1 || true
          fi
          if ! printf '%s\n' "$container_list" | /usr/bin/grep -q "Role:.*Recovery"; then
            /usr/sbin/diskutil apfs addVolume "$stub_parent_container" APFS Recovery -role R >/dev/null 2>&1 || true
          fi

          # Install minimal Asahi-style SystemVersion stub layout & boot binary & 1TR script
          /bin/mkdir -p "$stub_mount/System/Library/CoreServices"
          /bin/cp "$meta_stub_dir/System/Library/CoreServices/SystemVersion.plist" "$stub_mount/System/Library/CoreServices/SystemVersion.plist"
          /bin/cp "$meta_stub_dir/System/Library/CoreServices/PlatformSupport.plist" "$stub_mount/System/Library/CoreServices/PlatformSupport.plist"
          /bin/cp "$boot_bin_src" "$stub_mount/$boot_bin_name"
          /bin/cp "$meta_stub_dir/setup_1tr.sh" "$stub_mount/setup_1tr.sh"
          /bin/chmod 755 "$stub_mount/setup_1tr.sh"
          /usr/sbin/diskutil apfs updatePreboot "$stub_dev" >/dev/null 2>&1 || true
          echo "[STUB] AsiWin APFS Stub OS ready at $stub_mount (container=$stub_parent_container, store=$stub_phys_store)."
        }
        """#
    }
}
