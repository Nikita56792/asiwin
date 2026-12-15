import CryptoKit
import Foundation

// MARK: - AsiWin APFS Stub OS Manager (Multi-SoC M2/M4 + macOS 26+ Safe 1TR)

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

public struct BootBinDigests: Equatable, Sendable {
    public let sha256: String
    public let md5: String

    public init(sha256: String, md5: String) {
        self.sha256 = sha256
        self.md5 = md5
    }
}

public struct MacOSStubSafetyPolicy: Equatable, Sendable {
    public let macOSVersion: String
    public let macOSMajor: Int?
    public let isTahoeOrNewer: Bool
    public let hollowStubAllowed: Bool
    public let requiresRealVolumeGroup: Bool
    public let guidance: String

    public init(
        macOSVersion: String,
        macOSMajor: Int?,
        isTahoeOrNewer: Bool,
        hollowStubAllowed: Bool,
        requiresRealVolumeGroup: Bool,
        guidance: String
    ) {
        self.macOSVersion = macOSVersion
        self.macOSMajor = macOSMajor
        self.isTahoeOrNewer = isTahoeOrNewer
        self.hollowStubAllowed = hollowStubAllowed
        self.requiresRealVolumeGroup = requiresRealVolumeGroup
        self.guidance = guidance
    }
}

public enum StubOSError: Error, LocalizedError, Equatable {
    case hollowStubBlockedOnMacOS26(version: String, guidance: String)

    public var errorDescription: String? {
        switch self {
        case .hollowStubBlockedOnMacOS26(let version, let guidance):
            return "SAFETY REFUSAL (macOS \(version)): создание пустого APFS-стаба заблокировано во избежание паники 'bsd_init: rootvp not authenticated'. \(guidance)"
        }
    }
}

public struct RecoveryInstallConfig: Codable, Equatable, Sendable {
    public let schema: Int
    public let volumeName: String
    public let systemUUID: String
    public let groupUUID: String
    public let protectedMacOSGroupUUID: String?
    public let espUUID: String?
    public let bootMode: String
    public let executeWindowMiB: Int
    public let stage1SlotMiB: Int
    public let stage1RelPath: String
    public let stage1Sha256: String
    public let stage1ExpandedRelPath: String?
    public let stage1ExpandedSha256: String?
    public let ownerShortName: String?

    public init(
        schema: Int = 1,
        volumeName: String = StubOSManager.stubVolumeName,
        systemUUID: String = "11111111-2222-4333-8444-555555555555",
        groupUUID: String = "22222222-3333-4444-8555-666666666666",
        protectedMacOSGroupUUID: String? = nil,
        espUUID: String? = Phase2DeployGenerator.placeholderWinEspGuid,
        bootMode: String = "macho",
        executeWindowMiB: Int = 128,
        stage1SlotMiB: Int = 16,
        stage1RelPath: String = "AsiWinRecovery/Payloads/stage1.macho",
        stage1Sha256: String,
        stage1ExpandedRelPath: String? = "AsiWinRecovery/Payloads/stage1-ctxr.macho",
        stage1ExpandedSha256: String? = nil,
        ownerShortName: String? = nil
    ) {
        self.schema = schema
        self.volumeName = volumeName
        self.systemUUID = systemUUID
        self.groupUUID = groupUUID
        self.protectedMacOSGroupUUID = protectedMacOSGroupUUID
        self.espUUID = espUUID
        self.bootMode = bootMode
        self.executeWindowMiB = executeWindowMiB
        self.stage1SlotMiB = stage1SlotMiB
        self.stage1RelPath = stage1RelPath
        self.stage1Sha256 = stage1Sha256.lowercased()
        self.stage1ExpandedRelPath = stage1ExpandedRelPath
        self.stage1ExpandedSha256 = stage1ExpandedSha256?.lowercased()
        self.ownerShortName = ownerShortName
    }
}

public struct RecoveryPayloadArtifacts: Equatable, Sendable {
    public let installConfigURL: URL
    public let stage1MachOURL: URL?
    public let stage1Sha256: String
    public let bootMode: String

    public init(
        installConfigURL: URL,
        stage1MachOURL: URL?,
        stage1Sha256: String,
        bootMode: String
    ) {
        self.installConfigURL = installConfigURL
        self.stage1MachOURL = stage1MachOURL
        self.stage1Sha256 = stage1Sha256
        self.bootMode = bootMode
    }
}

public enum StubOSManager {
    public static let stubVolumeName = "AsiWin"
    public static let stubMountPoint = "/Volumes/AsiWin"
    public static let stubSizeBytes: UInt64 = 2_560 * 1_048_576      // 2.5 GiB (macOS <= 15)
    public static let macOS26StubSizeBytes: UInt64 = 6 * 1_073_741_824 // 6.0 GiB AEA1 APFS Stub (macOS 26+)
    public static let setup1TRScriptFileName = "setup_1tr.sh"
    public static let recoveryInstallConfigFileName = "install-config.json"
    public static let setup1TRCommandPath = "/Volumes/AsiWin/setup_1tr.sh"
    public static let kmutilEntryPoint = 2048
    public static let kmutilLowestVirtualAddress = 0
    public static let macOSTahoeMajor = 26

    public static func stubSizeBytes(forMacOSVersion macOSVersion: String) -> UInt64 {
        isHollowStubBlocked(macOSVersion: macOSVersion) ? macOS26StubSizeBytes : stubSizeBytes
    }

    public static let macOS26RealVolumeGroupWorkflow =
        "macOS 26+ (Tahoe/27+) проверяет подлинность корневого APFS-тома и падает с 'bsd_init: rootvp not authenticated' на пустых (hollow) APFS-стабах. Установите минимальную 2-ю копию macOS в отдельный APFS-контейнер/том, загрузитесь в 1TR для этого тома и выполните `bputil -nc -v <VGID>` + `kmutil configure-boot` (основной Macintosh HD остаётся на Full Security)."

    // MARK: - Multi-SoC Boot Binary & Board ID Tables (M2 T8112 + M4 T8132 / T6040 / T6041)

    public static let supportedSoCIds: [String] = [
        "t8112",
        "t8132",
        "t6040",
        "t6041"
    ]

    public static let defaultBootBinBySoC: [String: String] = [
        "t8112": "asiwin-t8112-boot.bin",
        "t8132": "asiwin-t8132-boot.bin",
        "t6040": "asiwin-t6040-boot.bin",
        "t6041": "asiwin-t6041-boot.bin",
        "t8103": "asiwin-t8103-boot.bin",
        "t6020": "asiwin-t6020-boot.bin",
        "t6021": "asiwin-t6021-boot.bin",
        "t8122": "asiwin-t8122-boot.bin",
        "t6030": "asiwin-t6030-boot.bin",
        "t6031": "asiwin-t6031-boot.bin",
        "t6000": "asiwin-t6000-boot.bin",
        "t6001": "asiwin-t6001-boot.bin"
    ]

    public static let supportedModelsBySoC: [String: [String]] = [
        "t8112": ["Mac14,2", "Mac14,15", "Mac14,7", "Mac14,12"],
        "t8132": ["Mac16,1", "Mac16,2", "Mac16,3", "Mac16,10", "Mac16,12", "Mac16,13"],
        "t6040": ["Mac16,7", "Mac16,8", "Mac16,11"],
        "t6041": ["Mac16,5", "Mac16,6", "Mac16,9"]
    ]

    public static let boardIdsByModel: [String: [String]] = [
        // M2 (T8112)
        "Mac14,2": ["J413AP"],
        "Mac14,15": ["J415AP"],
        "Mac14,7": ["J493AP"],
        "Mac14,12": ["J473AP"],
        // M4 (T8132)
        "Mac16,1": ["J604AP"],
        "Mac16,2": ["J623AP"],
        "Mac16,3": ["J624AP"],
        "Mac16,10": ["J773AP"],
        "Mac16,12": ["J713AP", "J613AP"],
        "Mac16,13": ["J715AP", "J615AP"],
        // M4 Pro (T6040)
        "Mac16,7": ["J616sAP"],
        "Mac16,8": ["J614sAP"],
        "Mac16,11": ["J773sAP"],
        // M4 Max (T6041)
        "Mac16,5": ["J616cAP"],
        "Mac16,6": ["J614cAP"],
        "Mac16,9": ["J575AP"]
    ]

    public static let defaultSupportedModels: [String] = [
        "Mac14,2", "Mac14,15", "Mac14,7", "Mac14,12",
        "Mac16,1", "Mac16,2", "Mac16,3",
        "Mac16,5", "Mac16,6", "Mac16,7", "Mac16,8", "Mac16,9",
        "Mac16,10", "Mac16,11", "Mac16,12", "Mac16,13"
    ]

    public static let defaultSupportedBoardIds: [String] = [
        "J413AP", "J415AP", "J493AP", "J473AP",
        "J604AP", "J623AP", "J624AP",
        "J616cAP", "J614cAP", "J616sAP", "J614sAP",
        "J575AP", "J773AP", "J773sAP",
        "J713AP", "J613AP", "J715AP", "J615AP"
    ]

    public static func bootBinName(forSocId socId: String?) -> String {
        let norm = (socId ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if let known = defaultBootBinBySoC[norm] {
            return known
        }
        if norm.hasPrefix("t") && norm.count >= 5 && norm.allSatisfy({ $0.isLetter || $0.isNumber }) {
            return "asiwin-\(norm)-boot.bin"
        }
        return "asiwin-t8112-boot.bin"
    }

    public static func resolvedBoardIds(forModels models: [String], socId: String? = nil) -> [String] {
        var result: [String] = []
        func appendUnique(_ boardId: String) {
            if !result.contains(boardId) {
                result.append(boardId)
            }
        }
        for model in models {
            if let mapped = boardIdsByModel[model] {
                mapped.forEach(appendUnique)
            }
        }
        if let soc = socId?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased(),
           let socModels = supportedModelsBySoC[soc] {
            for model in socModels {
                boardIdsByModel[model]?.forEach(appendUnique)
            }
        }
        return result.isEmpty ? defaultSupportedBoardIds : result
    }

    // MARK: - macOS 26+ (Tahoe/27+) Hollow Stub Safety Gate

    public static func parseMacOSMajorVersion(_ macOSVersion: String) -> Int? {
        let trimmed = macOSVersion.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, trimmed.lowercased() != "unknown" else { return nil }
        let firstComponent = trimmed.split(separator: ".").first.map(String.init) ?? ""
        return Int(firstComponent)
    }

    public static func evaluateMacOSStubSafety(
        macOSVersion: String,
        confirmRealVolumeGroup: Bool = false
    ) -> MacOSStubSafetyPolicy {
        let major = parseMacOSMajorVersion(macOSVersion)
        let isTahoeOrNewer = (major ?? 0) >= macOSTahoeMajor
        let hollowAllowed = !isTahoeOrNewer
        let cleanVer = macOSVersion.trimmingCharacters(in: .whitespacesAndNewlines)
        return MacOSStubSafetyPolicy(
            macOSVersion: cleanVer.isEmpty ? "unknown" : cleanVer,
            macOSMajor: major,
            isTahoeOrNewer: isTahoeOrNewer,
            hollowStubAllowed: hollowAllowed,
            requiresRealVolumeGroup: isTahoeOrNewer && !confirmRealVolumeGroup,
            guidance: macOS26RealVolumeGroupWorkflow
        )
    }

    public static func isHollowStubBlocked(macOSVersion: String) -> Bool {
        evaluateMacOSStubSafety(macOSVersion: macOSVersion).isTahoeOrNewer
    }

    // MARK: - Swift CryptoKit Digests (Zero Shell shasum/awk)

    public static func computeBootBinDigests(data: Data) -> BootBinDigests {
        let sha = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
        let md5 = Insecure.MD5.hash(data: data).map { String(format: "%02x", $0) }.joined()
        return BootBinDigests(sha256: sha, md5: md5)
    }

    public static func computeBootBinDigests(at url: URL) throws -> BootBinDigests {
        let data = try Data(contentsOf: url, options: .mappedIfSafe)
        return computeBootBinDigests(data: data)
    }

    // MARK: - 1TR kmutil Command & User Instruction

    /// Exact kmutil configure-boot command targeting the AsiWin APFS volume.
    /// NEVER targets NTFS (`/Volumes/WIN11`) or `Macintosh HD` (keeping Macintosh HD on Full Security!).
    public static func renderKmutilConfigureBootCommand(
        bootBinName: String? = nil,
        socId: String? = nil,
        stubMountPoint: String = StubOSManager.stubMountPoint
    ) -> String {
        let resolvedName = bootBinName ?? Self.bootBinName(forSocId: socId)
        let safeBin = URL(fileURLWithPath: resolvedName).lastPathComponent
        return "kmutil configure-boot -c \(stubMountPoint)/\(safeBin) --raw --entry-point \(kmutilEntryPoint) --lowest-virtual-address \(kmutilLowestVirtualAddress) -v \(stubMountPoint)"
    }

    /// Clear single-command instruction for the user in Apple 1TR Recovery Terminal.
    public static func oneCommand1TRInstruction() -> String {
        setup1TRCommandPath
    }

    // MARK: - Minimal macOS Stub OS Metadata Plists (macOS <= 15 Only)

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
        supportedModels: [String] = StubOSManager.defaultSupportedModels,
        supportedBoardIds: [String]? = nil,
        socId: String? = nil
    ) throws -> String {
        var uniqueModels: [String] = []
        for m in supportedModels {
            let trimmed = m.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmed.isEmpty && !uniqueModels.contains(trimmed) {
                uniqueModels.append(trimmed)
            }
        }
        if let soc = socId?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased(),
           let socModels = supportedModelsBySoC[soc] {
            for m in socModels where !uniqueModels.contains(m) {
                uniqueModels.append(m)
            }
        }
        if uniqueModels.isEmpty {
            uniqueModels = defaultSupportedModels
        }
        let boardIds = supportedBoardIds ?? resolvedBoardIds(forModels: uniqueModels, socId: socId)
        let dict: [String: Any] = [
            "SupportedBoardIds": boardIds,
            "SupportedModelProperties": uniqueModels
        ]
        let data = try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
        guard let xml = String(data: data, encoding: .utf8) else {
            throw NSError(domain: "AsiWinStubOS", code: 2, userInfo: [NSLocalizedDescriptionKey: "UTF-8 encode failed"])
        }
        return xml
    }

    // MARK: - /Volumes/AsiWin/setup_1tr.sh Generator (Pure POSIX /bin/sh + 1TR-Safe md5 -q, ZERO shasum/awk)

    public static func render1TRSetupScript(
        bootBinName: String? = nil,
        socId: String? = nil,
        winFlagsHex: String = BootSecurityProfile.gamingPerformance.canonicalM4WinFlagsHex,
        expectedBootBinMd5: String? = nil,
        expectedBootBinSha256: String? = nil
    ) -> String {
        _ = expectedBootBinSha256 // 1TR RecoveryOS lacks shasum/awk; 1TR verifies md5 -q (CryptoKit SHA-256 runs on host).
        let resolvedName = bootBinName ?? Self.bootBinName(forSocId: socId)
        let safeBin = URL(fileURLWithPath: resolvedName).lastPathComponent
        let md5Line = (expectedBootBinMd5 ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return """
        #!/bin/sh
        set -eu

        # AsiWin 1-Command Apple 1TR Boot Policy Authorizer (macOS 14/15/26+/27+ 1TR-safe)
        # Pure POSIX /bin/sh + 1TR-native `md5 -q` (minimal RecoveryOS binary set only).
        # Target: APFS boot volume /Volumes/AsiWin (NEVER NTFS /Volumes/WIN11, NEVER Macintosh HD!)
        # Macintosh HD remains untouched on Apple Full Security.

        STUB_VOL="/Volumes/AsiWin"
        BOOT_BIN_NAME="\(safeBin)"
        BOOT_BIN="${STUB_VOL}/${BOOT_BIN_NAME}"
        EXPECTED_MD5="\(md5Line)"
        WIN_FLAGS="\(winFlagsHex)"

        echo "========================================================================"
        echo " AsiWin 1TR Boot Authorization (Target: ${STUB_VOL})"
        echo " Macintosh HD stays on Full Security (untouched)"
        echo "========================================================================"

        case "$STUB_VOL" in
            "/Volumes/WIN11"|"/Volumes/Macintosh HD"|"/Volumes/Macintosh HD - Data"|"/")
                echo "[ERROR] SAFETY REFUSAL: kmutil must target APFS volume /Volumes/AsiWin, never WIN11 or Macintosh HD." >&2
                exit 1
                ;;
        esac

        if [ ! -d "$STUB_VOL" ]; then
            echo "[INFO] Mounting AsiWin APFS volume..."
            /usr/sbin/diskutil mount "AsiWin" >/dev/null 2>&1 || true
        fi

        if [ ! -d "$STUB_VOL" ]; then
            echo "[ERROR] APFS boot volume not mounted at ${STUB_VOL}." >&2
            echo "Run: diskutil list   and mount the 'AsiWin' APFS volume first." >&2
            exit 1
        fi

        if [ ! -f "$BOOT_BIN" ]; then
            echo "[ERROR] Missing ASIBOOT0 payload: ${BOOT_BIN}" >&2
            exit 1
        fi

        # Verify ASIBOOT0 magic exists in boot binary before invoking kmutil
        if ! /usr/bin/grep -a -q "ASIBOOT0" "$BOOT_BIN"; then
            echo "[ERROR] ${BOOT_BIN} does not contain valid ASIBOOT0 signature." >&2
            exit 1
        fi

        if [ -n "$EXPECTED_MD5" ] && command -v md5 >/dev/null 2>&1; then
            ACTUAL_MD5="$(md5 -q "$BOOT_BIN")"
            if [ "$ACTUAL_MD5" != "$EXPECTED_MD5" ]; then
                echo "[ERROR] MD5 mismatch on ${BOOT_BIN}!" >&2
                echo "  expected: $EXPECTED_MD5" >&2
                echo "  actual  : $ACTUAL_MD5" >&2
                exit 1
            fi
            echo "[OK] Verified ASIBOOT0 MD5: ${ACTUAL_MD5}"
        fi

        echo "[INFO] Configuring custom boot object on APFS volume (${STUB_VOL}) [WIN_FLAGS=${WIN_FLAGS}]..."
        echo "[CMD]  kmutil configure-boot -c ${BOOT_BIN} --raw --entry-point \(kmutilEntryPoint) --lowest-virtual-address \(kmutilLowestVirtualAddress) -v ${STUB_VOL}"

        kmutil configure-boot -c "${BOOT_BIN}" --raw --entry-point \(kmutilEntryPoint) --lowest-virtual-address \(kmutilLowestVirtualAddress) -v "${STUB_VOL}"

        echo ""
        echo "========================================================================"
        echo " SUCCESS! AsiWin APFS boot volume is authorized in Apple SEP/LocalPolicy."
        echo " Macintosh HD remains on Full Security."
        echo " Next step: type 'reboot' (Phase-2 WinPE will deploy Windows 11 automatically)."
        echo " To return to macOS anytime: hold the Power button -> select Macintosh HD."
        echo "========================================================================"
        """
    }

    // MARK: - Materialize Stub OS Files (Blocks Hollow Stubs on macOS 26+ Unless Real VG Confirmed)

    public static func materializeStubOSFiles(
        at stubRoot: URL,
        bootBinName: String? = nil,
        socId: String? = nil,
        macOSVersion: String = "15.2",
        macOSBuild: String = "24C101",
        supportedModels: [String] = StubOSManager.defaultSupportedModels,
        winFlagsHex: String = BootSecurityProfile.gamingPerformance.canonicalM4WinFlagsHex,
        expectedBootBinMd5: String? = nil,
        expectedBootBinSha256: String? = nil,
        bootBinSourceURL: URL? = nil,
        confirmRealVolumeGroup: Bool = false
    ) throws -> StubOSArtifacts {
        let safety = evaluateMacOSStubSafety(
            macOSVersion: macOSVersion,
            confirmRealVolumeGroup: confirmRealVolumeGroup
        )
        if !safety.hollowStubAllowed && !confirmRealVolumeGroup {
            throw StubOSError.hollowStubBlockedOnMacOS26(
                version: safety.macOSVersion,
                guidance: safety.guidance
            )
        }

        let resolvedBootName = bootBinName ?? Self.bootBinName(forSocId: socId)
        var resolvedMd5 = expectedBootBinMd5
        if resolvedMd5 == nil, let srcURL = bootBinSourceURL, FileManager.default.fileExists(atPath: srcURL.path) {
            resolvedMd5 = try? computeBootBinDigests(at: srcURL).md5
        }

        let fm = FileManager.default
        let coreServicesDir = stubRoot
            .appendingPathComponent("System", isDirectory: true)
            .appendingPathComponent("Library", isDirectory: true)
            .appendingPathComponent("CoreServices", isDirectory: true)

        let sysVerURL = coreServicesDir.appendingPathComponent("SystemVersion.plist")
        let platSupURL = coreServicesDir.appendingPathComponent("PlatformSupport.plist")
        let setupScriptURL = stubRoot.appendingPathComponent(setup1TRScriptFileName)
        let bootDestURL = stubRoot.appendingPathComponent(URL(fileURLWithPath: resolvedBootName).lastPathComponent)

        try fm.createDirectory(at: stubRoot, withIntermediateDirectories: true)

        // Only write minimal SystemVersion/PlatformSupport metadata on macOS <= 15 hollow stubs.
        // On macOS 26+ with a confirmed real minimal 2nd macOS VG, NEVER fabricate/overwrite Apple's sealed SystemVersion.plist!
        if safety.hollowStubAllowed {
            try fm.createDirectory(at: coreServicesDir, withIntermediateDirectories: true)
            let sysVerXML = try renderSystemVersionPlist(macOSVersion: macOSVersion, macOSBuild: macOSBuild)
            let platSupXML = try renderPlatformSupportPlist(supportedModels: supportedModels, socId: socId)
            try sysVerXML.write(to: sysVerURL, atomically: true, encoding: .utf8)
            try platSupXML.write(to: platSupURL, atomically: true, encoding: .utf8)
        }

        let setupScript = render1TRSetupScript(
            bootBinName: resolvedBootName,
            socId: socId,
            winFlagsHex: winFlagsHex,
            expectedBootBinMd5: resolvedMd5,
            expectedBootBinSha256: expectedBootBinSha256
        )
        try setupScript.write(to: setupScriptURL, atomically: true, encoding: .utf8)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: setupScriptURL.path)

        return StubOSArtifacts(
            systemVersionPlistURL: sysVerURL,
            platformSupportPlistURL: platSupURL,
            setup1TRScriptURL: setupScriptURL,
            bootBinDestinationURL: bootDestURL
        )
    }

    // MARK: - macOS 26+ RecoveryApp install-config.json & MachOBootObject CTXR Staging

    public static func renderRecoveryInstallConfigJSON(_ config: RecoveryInstallConfig) throws -> String {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        let data = try encoder.encode(config)
        guard let text = String(data: data, encoding: .utf8) else {
            throw NSError(domain: "AsiWinStubOS", code: 3, userInfo: [NSLocalizedDescriptionKey: "UTF-8 encode failed"])
        }
        return text + "\n"
    }

    /// Prepares `AsiWinRecovery/install-config.json` and (on M4/M5/M6 or when raw boot.bin is present)
    /// wraps the Stage-1 boot binary using `MachOBootObject.wrapRawToMachO(...)` so `AsiWin Recovery.app`
    /// can perform 1TR enrollment cleanly on macOS 26+ without needing a hollow `/Volumes/AsiWin` stub.
    public static func materializeRecoveryAppPayload(
        at recoveryDir: URL,
        socId: String?,
        bootBinSourceURL: URL?,
        espPartitionGuid: String = Phase2DeployGenerator.placeholderWinEspGuid,
        volumeName: String = StubOSManager.stubVolumeName,
        ownerShortName: String? = NSUserName()
    ) throws -> RecoveryPayloadArtifacts {
        let fm = FileManager.default
        let payloadsDir = recoveryDir.appendingPathComponent("Payloads", isDirectory: true)
        try fm.createDirectory(at: payloadsDir, withIntermediateDirectories: true)

        let usesMachO: Bool
        if let soc = socId, let needCtxr = try? MachOBootObject.usesExecuteWindow(socIdentifier: soc) {
            usesMachO = needCtxr
        } else {
            usesMachO = false
        }
        let bootMode = usesMachO ? "macho" : "raw"

        var stage1MachOURL: URL? = nil
        var stage1Sha256 = String(repeating: "0", count: 64)
        let stage1RelPath: String

        if let srcURL = bootBinSourceURL,
           fm.fileExists(atPath: srcURL.path),
           let rawData = try? Data(contentsOf: srcURL),
           !rawData.isEmpty {
            if usesMachO && rawData.count > Int(MachOBootObject.defaultEntryOffset) {
                let machoData = try MachOBootObject.wrapRawToMachO(rawData)
                let outURL = payloadsDir.appendingPathComponent("stage1.macho")
                try machoData.write(to: outURL, options: .atomic)
                stage1MachOURL = outURL
                stage1Sha256 = computeBootBinDigests(data: machoData).sha256
                stage1RelPath = "AsiWinRecovery/Payloads/stage1.macho"
            } else {
                let outURL = payloadsDir.appendingPathComponent("stage1.bin")
                try rawData.write(to: outURL, options: .atomic)
                stage1MachOURL = outURL
                stage1Sha256 = computeBootBinDigests(data: rawData).sha256
                stage1RelPath = "AsiWinRecovery/Payloads/stage1.bin"
            }
        } else {
            stage1RelPath = usesMachO ? "AsiWinRecovery/Payloads/stage1.macho" : "AsiWinRecovery/Payloads/stage1.bin"
        }

        let config = RecoveryInstallConfig(
            schema: 1,
            volumeName: volumeName,
            espUUID: Phase2DeployGenerator.normalizeGuid(espPartitionGuid),
            bootMode: bootMode,
            executeWindowMiB: Int(MachOBootObject.defaultWindowBytes >> 20),
            stage1SlotMiB: Int(MachOBootObject.defaultSlotBytes >> 20),
            stage1RelPath: stage1RelPath,
            stage1Sha256: stage1Sha256,
            stage1ExpandedRelPath: usesMachO ? "AsiWinRecovery/Payloads/stage1-ctxr.macho" : nil,
            stage1ExpandedSha256: nil,
            ownerShortName: ownerShortName
        )

        let configURL = recoveryDir.appendingPathComponent(recoveryInstallConfigFileName)
        let configJSON = try renderRecoveryInstallConfigJSON(config)
        try configJSON.write(to: configURL, atomically: true, encoding: .utf8)

        return RecoveryPayloadArtifacts(
            installConfigURL: configURL,
            stage1MachOURL: stage1MachOURL,
            stage1Sha256: stage1Sha256,
            bootMode: bootMode
        )
    }

    // MARK: - Preboot Binding Helper Shell Function for Privileged Live Script (Zero awk/shasum/python3)

    /// Returns a self-contained POSIX/bash function `asiwin_provision_apfs_stub` (zero python3, zero awk)
    /// that enforces the macOS 26+ hollow-stub block (unless `ASIWIN_CONFIRM_REAL_MACOS_VG=1`),
    /// binds Preboot/Recovery roles inside the newly created 2.5 GiB `AsiWin` APFS container on macOS <= 15
    /// (NEVER touching `Macintosh HD`'s container!), copies the SoC-specific boot binary (`asiwin-{soc}-boot.bin`),
    /// and writes executable `/Volumes/AsiWin/setup_1tr.sh`.
    public static func renderProvisioningShellFunction() -> String {
        #"""
        asiwin_extract_diskutil_field() {
          local info_text="$1"
          local field_label="$2"
          local line=""
          while IFS= read -r line; do
            case "$line" in
              *"${field_label}:"*)
                local val="${line#*:}"
                val="${val#"${val%%[![:space:]]*}"}"
                val="${val%"${val##*[![:space:]]}"}"
                printf '%s\n' "$val"
                return 0
                ;;
            esac
          done <<EOF
        $info_text
        EOF
          return 0
        }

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

          local host_ver host_major
          host_ver="$(/usr/bin/sw_vers -productVersion 2>/dev/null || echo "15.0")"
          host_major="${host_ver%%.*}"
          if [[ "${host_major:-0}" -ge 26 && "${ASIWIN_CONFIRM_REAL_MACOS_VG:-0}" != "1" ]]; then
            echo "[STUB] SAFETY REFUSAL (macOS ${host_ver}): hollow APFS stub panics with 'bsd_init: rootvp not authenticated'. Use a real minimal 2nd macOS volume group." >&2
            return 1
          fi

          if [[ "${host_major:-0}" -ge 26 ]]; then
            # macOS 26+ real minimal 2nd macOS volume group / AEA1 stub:
            # NEVER crash when hollow /Volumes/AsiWin was intentionally skipped!
            if [[ ! -d "$stub_mount" ]]; then
              echo "[STUB] macOS ${host_ver}: /Volumes/AsiWin not mounted (hollow stub skipped); RecoveryApp payload & setup_1tr.sh are staged on /Volumes/WINESP/EFI/ASIWIN/Recovery/."
              return 0
            fi
            local stub_info stub_dev stub_parent_container stub_phys_store
            stub_info="$(/usr/sbin/diskutil info "$stub_mount" 2>/dev/null || true)"
            stub_phys_store="$(asiwin_extract_diskutil_field "$stub_info" "APFS Physical Store")"
            if [[ "$stub_phys_store" == "$macos_apfs_store" || "$stub_phys_store" == "disk0s2" ]]; then
              echo "[STUB] SAFETY REFUSAL: AsiWin physical store ($stub_phys_store) matches macOS APFS store ($macos_apfs_store)!" >&2
              return 1
            fi
            /usr/bin/cmp -s "$boot_bin_src" "$stub_mount/$boot_bin_name" 2>/dev/null || /bin/cp "$boot_bin_src" "$stub_mount/$boot_bin_name"
            /usr/bin/cmp -s "$meta_stub_dir/setup_1tr.sh" "$stub_mount/setup_1tr.sh" 2>/dev/null || /bin/cp "$meta_stub_dir/setup_1tr.sh" "$stub_mount/setup_1tr.sh"
            /bin/chmod 755 "$stub_mount/setup_1tr.sh"
            if [[ -d "$meta_stub_dir/../recovery" ]]; then
              /bin/mkdir -p "$stub_mount/AsiWinRecovery"
              /bin/cp -R "$meta_stub_dir/../recovery/"* "$stub_mount/AsiWinRecovery/" 2>/dev/null || true
            fi
            echo "[STUB] AsiWin real macOS VG 1TR payload staged at $stub_mount (store=${stub_phys_store:-unknown})."
            return 0
          fi

          local stub_info stub_dev stub_parent_container stub_phys_store
          stub_info="$(/usr/sbin/diskutil info "$stub_mount" 2>/dev/null || true)"
          stub_dev="$(asiwin_extract_diskutil_field "$stub_info" "Device Identifier")"
          stub_parent_container="$(asiwin_extract_diskutil_field "$stub_info" "APFS Container")"
          stub_phys_store="$(asiwin_extract_diskutil_field "$stub_info" "APFS Physical Store")"

          if [[ -z "$stub_dev" || -z "$stub_parent_container" ]]; then
            echo "[STUB] Could not resolve AsiWin APFS container at $stub_mount." >&2
            return 1
          fi
          if [[ "$stub_phys_store" == "$macos_apfs_store" || "$stub_phys_store" == "disk0s2" ]]; then
            echo "[STUB] SAFETY REFUSAL: AsiWin physical store ($stub_phys_store) matches macOS APFS store ($macos_apfs_store)!" >&2
            return 1
          fi

          # Ensure Preboot (role B) and Recovery (role R) auxiliary volumes exist inside the AsiWin APFS container (macOS <= 15)
          local container_list
          container_list="$(/usr/sbin/diskutil apfs list "$stub_parent_container" 2>/dev/null || true)"
          if ! printf '%s\n' "$container_list" | /usr/bin/grep -q "Role:.*Preboot"; then
            /usr/sbin/diskutil apfs addVolume "$stub_parent_container" APFS Preboot -role B >/dev/null 2>&1 || true
          fi
          if ! printf '%s\n' "$container_list" | /usr/bin/grep -q "Role:.*Recovery"; then
            /usr/sbin/diskutil apfs addVolume "$stub_parent_container" APFS Recovery -role R >/dev/null 2>&1 || true
          fi

          # Ensure minimal SystemVersion/PlatformSupport metadata, boot binary & 1TR script (skip redundant copies if already identical)
          /bin/mkdir -p "$stub_mount/System/Library/CoreServices"
          /usr/bin/cmp -s "$meta_stub_dir/System/Library/CoreServices/SystemVersion.plist" "$stub_mount/System/Library/CoreServices/SystemVersion.plist" 2>/dev/null || \
            /bin/cp "$meta_stub_dir/System/Library/CoreServices/SystemVersion.plist" "$stub_mount/System/Library/CoreServices/SystemVersion.plist"
          /usr/bin/cmp -s "$meta_stub_dir/System/Library/CoreServices/PlatformSupport.plist" "$stub_mount/System/Library/CoreServices/PlatformSupport.plist" 2>/dev/null || \
            /bin/cp "$meta_stub_dir/System/Library/CoreServices/PlatformSupport.plist" "$stub_mount/System/Library/CoreServices/PlatformSupport.plist"
          /usr/bin/cmp -s "$boot_bin_src" "$stub_mount/$boot_bin_name" 2>/dev/null || \
            /bin/cp "$boot_bin_src" "$stub_mount/$boot_bin_name"
          /usr/bin/cmp -s "$meta_stub_dir/setup_1tr.sh" "$stub_mount/setup_1tr.sh" 2>/dev/null || \
            /bin/cp "$meta_stub_dir/setup_1tr.sh" "$stub_mount/setup_1tr.sh"
          /bin/chmod 755 "$stub_mount/setup_1tr.sh"
          /usr/sbin/diskutil apfs updatePreboot "$stub_dev" >/dev/null 2>&1 || true
          echo "[STUB] AsiWin APFS Stub OS ready at $stub_mount (container=$stub_parent_container, store=$stub_phys_store)."
        }
        """#
    }
}
