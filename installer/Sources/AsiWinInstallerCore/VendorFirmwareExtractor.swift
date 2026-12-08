import CryptoKit
import Foundation

// MARK: - Live IODeviceTree Identity (Zero Hardcoded Wrong Codename)

public struct IODeviceTreeIdentity: Codable, Equatable, Sendable {
    public let hwModel: String               // e.g. "Mac14,2", "Mac16,5", "Mac16,9"
    public let boardId: String               // e.g. "j413", "j616", "j614", "j613", "j575"
    public let wlanBoardCodename: String     // e.g. "hokkaido" (J413), "snake" (J415), "hostomel" (J616)
    public let antennaSku: String            // e.g. "X0", "X2", "X3", "ID"
    public let wifiChipSubdir: String        // e.g. "C-4387__s-C2", "C-4388__s-C2", "C-4378__s-B1"
    public let compatibleTokens: [String]

    public var chipFamilyTag: String {
        let sub = wifiChipSubdir.lowercased()
        if sub.contains("4388") { return "4388c2" }
        if sub.contains("4378") { return "4378b1" }
        return "4387c2"
    }

    public var chipNumericId: String {
        let sub = wifiChipSubdir.lowercased()
        if sub.contains("4388") { return "4388" }
        if sub.contains("4378") { return "4378" }
        return "4387"
    }

    public var canonicalWifiPrefix: String {
        let board = wlanBoardCodename.lowercased()
        let sku = antennaSku.trimmingCharacters(in: .whitespacesAndNewlines)
        let base = "brcmfmac\(chipFamilyTag)-pcie.apple,\(board)"
        if sku.isEmpty {
            return base
        }
        return "\(base)-\(sku)"
    }

    public var canonicalBtPrefix: String {
        let board = wlanBoardCodename.lowercased()
        let sku = antennaSku.trimmingCharacters(in: .whitespacesAndNewlines)
        let base = "brcmbt\(chipFamilyTag)-apple,\(board)"
        if sku.isEmpty {
            return base
        }
        return "\(base)-\(sku)"
    }

    public var tpmtFirmwareFileName: String {
        "tpmtfw-\(boardId.lowercased()).bin"
    }

    public var ispSetfileName: String {
        "isp-setfile-\(boardId.lowercased()).bin"
    }

    public init(
        hwModel: String,
        boardId: String,
        wlanBoardCodename: String,
        antennaSku: String,
        wifiChipSubdir: String = "C-4387__s-C2",
        compatibleTokens: [String] = []
    ) {
        self.hwModel = hwModel
        self.boardId = boardId
        self.wlanBoardCodename = wlanBoardCodename
        self.antennaSku = antennaSku
        self.wifiChipSubdir = wifiChipSubdir
        self.compatibleTokens = compatibleTokens
    }
}

public struct VendorFirmwareFileEntry: Codable, Equatable, Sendable {
    public let category: String          // "wifi", "bluetooth", "mtp", "isp"
    public let sourcePath: String
    public let stagedRelativePath: String
    public let aliasRelativePaths: [String]
    public let sizeBytes: UInt64
    public let sha256: String

    public init(
        category: String,
        sourcePath: String,
        stagedRelativePath: String,
        aliasRelativePaths: [String] = [],
        sizeBytes: UInt64,
        sha256: String
    ) {
        self.category = category
        self.sourcePath = sourcePath
        self.stagedRelativePath = stagedRelativePath
        self.aliasRelativePaths = aliasRelativePaths
        self.sizeBytes = sizeBytes
        self.sha256 = sha256
    }
}

public struct VendorFirmwareDiscovery: Codable, Equatable, Sendable {
    public let identity: IODeviceTreeIdentity
    public let wifiBinPath: String?
    public let wifiNvramPath: String?
    public let wifiClmbPath: String?
    public let wifiTxcapPath: String?
    public let btPtbPath: String?
    public let btFirmwarePath: String?
    public let tpmtFirmwarePath: String?
    public let ispFirmwarePath: String?
    public let ispSetfilePath: String?
    public let missingOptional: [String]

    public var hasCompleteWifiSet: Bool {
        wifiBinPath != nil && wifiNvramPath != nil && wifiClmbPath != nil
    }

    public var hasTrackpadFirmware: Bool {
        tpmtFirmwarePath != nil
    }

    public init(
        identity: IODeviceTreeIdentity,
        wifiBinPath: String?,
        wifiNvramPath: String?,
        wifiClmbPath: String?,
        wifiTxcapPath: String?,
        btPtbPath: String?,
        btFirmwarePath: String?,
        tpmtFirmwarePath: String?,
        ispFirmwarePath: String?,
        ispSetfilePath: String?,
        missingOptional: [String] = []
    ) {
        self.identity = identity
        self.wifiBinPath = wifiBinPath
        self.wifiNvramPath = wifiNvramPath
        self.wifiClmbPath = wifiClmbPath
        self.wifiTxcapPath = wifiTxcapPath
        self.btPtbPath = btPtbPath
        self.btFirmwarePath = btFirmwarePath
        self.tpmtFirmwarePath = tpmtFirmwarePath
        self.ispFirmwarePath = ispFirmwarePath
        self.ispSetfilePath = ispSetfilePath
        self.missingOptional = missingOptional
    }
}

public struct VendorFirmwareManifest: Codable, Equatable, Sendable {
    public let schemaVersion: Int
    public let extractedLocally: Bool
    public let redistributedAppleBlobs: Bool
    public let generatedAt: Date
    public let identity: IODeviceTreeIdentity
    public let outputDirectory: String
    public let extractedTpmtFirmwareRelativePath: String?
    public let files: [VendorFirmwareFileEntry]
    public let missingOptional: [String]

    public init(
        schemaVersion: Int = 2,
        extractedLocally: Bool = true,
        redistributedAppleBlobs: Bool = false,
        generatedAt: Date = Date(),
        identity: IODeviceTreeIdentity,
        outputDirectory: String,
        extractedTpmtFirmwareRelativePath: String?,
        files: [VendorFirmwareFileEntry],
        missingOptional: [String]
    ) {
        self.schemaVersion = schemaVersion
        self.extractedLocally = extractedLocally
        self.redistributedAppleBlobs = redistributedAppleBlobs
        self.generatedAt = generatedAt
        self.identity = identity
        self.outputDirectory = outputDirectory
        self.extractedTpmtFirmwareRelativePath = extractedTpmtFirmwareRelativePath
        self.files = files
        self.missingOptional = missingOptional
    }
}

public enum VendorFirmwareError: Error, LocalizedError, Equatable {
    case unsafeOutputPath(String)
    case readFailed(String)

    public var errorDescription: String? {
        switch self {
        case .unsafeOutputPath(let msg): return "Небезопасный путь для локального vendorfw: \(msg)"
        case .readFailed(let msg): return "Ошибка чтения локальной прошивки: \(msg)"
        }
    }
}

// MARK: - Dynamic Local Vendor Firmware Extractor (Zero Redistributed Apple Blobs)

public enum VendorFirmwareExtractor {
    public static let defaultStandaloneWinFlagsHex = "0x001F07FF"

    public static let defaultSearchRoots: [URL] = [
        URL(fileURLWithPath: "/usr/share/firmware/wifi", isDirectory: true),
        URL(fileURLWithPath: "/usr/share/firmware/bluetooth", isDirectory: true),
        URL(fileURLWithPath: "/System/Volumes/Preboot", isDirectory: true),
        URL(fileURLWithPath: "/usr/standalone/firmware", isDirectory: true)
    ]

    private static let forbiddenOutputPrefixes: [String] = [
        "/System", "/Preboot", "/Volumes/Preboot", "/System/Volumes/Preboot",
        "/usr", "/bin", "/sbin", "/etc", "/private/etc", "/Library", "/dev",
        "/Volumes/w11-dev/images"
    ]

    private static let prebootPruneDirNames: Set<String> = [
        "cryptex", "cryptex1", "system", "var", "private", "sbin", "bin", "lib", "libexec", "include", "share"
    ]

    // MARK: - Live IODeviceTree Probing & Parsing

    public static func probeLiveIODeviceTree() -> IODeviceTreeIdentity {
        let model = HardwareInspector.runReadOnlyCommand("/usr/sbin/sysctl", arguments: ["-n", "hw.model"])
            .stdout.trimmingCharacters(in: .whitespacesAndNewlines)
        let rootDT = HardwareInspector.runReadOnlyCommand(
            "/usr/sbin/ioreg",
            arguments: ["-p", "IODeviceTree", "-d", "2", "-l"],
            timeoutSeconds: 6.0
        ).stdout
        let wlanDT = HardwareInspector.runReadOnlyCommand(
            "/usr/sbin/ioreg",
            arguments: ["-p", "IODeviceTree", "-r", "-n", "wlan", "-l"],
            timeoutSeconds: 6.0
        ).stdout
        let wlanIO = HardwareInspector.runReadOnlyCommand(
            "/usr/sbin/ioreg",
            arguments: ["-p", "IOService", "-r", "-n", "wlan", "-l"],
            timeoutSeconds: 6.0
        ).stdout
        let fullWlanProps = HardwareInspector.runReadOnlyCommand(
            "/usr/sbin/ioreg",
            arguments: ["-p", "IODeviceTree", "-l"],
            timeoutSeconds: 8.0
        ).stdout
        let combined = [rootDT, wlanDT, wlanIO, fullWlanProps].joined(separator: "\n")
        return parseIODeviceTree(ioregOutput: combined, hwModelFallback: model.isEmpty ? nil : model)
    }

    public static func parseIODeviceTree(
        ioregOutput: String,
        hwModelFallback: String? = nil
    ) -> IODeviceTreeIdentity {
        var detectedModel = hwModelFallback?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        var compatibleTokens: [String] = []
        var moduleInstance = ""
        var brcmBoardType = ""
        var antennaSku = ""
        var chipSubdirFromPciOrId: String? = nil
        var chipSubdirFromCompat: String? = nil

        let lines = ioregOutput.components(separatedBy: .newlines)
        for rawLine in lines {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            guard !line.isEmpty else { continue }

            // "model" = <"Mac14,2"> or "model" = "Mac14,15"
            if detectedModel.isEmpty, line.contains("\"model\""), let val = extractFirstQuotedOrAngleToken(from: line, key: "model") {
                if val.hasPrefix("Mac") {
                    detectedModel = val
                }
            }

            // Priority 1: PCI IOName / device-id / subsystem-id / apple,brcm-chip / chip-id
            // (On Mac16,5 / T6041 live IODT, "compatible" still says "wlan-pcie,bcm4387" while PCI device-id is 0x4434!)
            if chipSubdirFromPciOrId == nil {
                if line.contains("\"IOName\""), let ioName = extractFirstQuotedOrAngleToken(from: line, key: "IOName")?.lowercased() {
                    if ioName.contains("pci14e4,4434") || ioName.contains("pci14e4,5f72") {
                        chipSubdirFromPciOrId = "C-4388__s-C2"
                    } else if ioName.contains("pci14e4,4433") || ioName.contains("pci14e4,5f71") {
                        chipSubdirFromPciOrId = "C-4387__s-C2"
                    } else if ioName.contains("pci14e4,4425") || ioName.contains("pci14e4,5f69") {
                        chipSubdirFromPciOrId = "C-4378__s-B1"
                    }
                }
            }
            if chipSubdirFromPciOrId == nil, line.contains("\"device-id\"") {
                if let devId = extractUInt32Property(from: line, key: "device-id") {
                    switch devId {
                    case 0x4434, 0x5F72:
                        chipSubdirFromPciOrId = "C-4388__s-C2"
                    case 0x4433, 0x5F71:
                        chipSubdirFromPciOrId = "C-4387__s-C2"
                    case 0x4425, 0x5F69:
                        chipSubdirFromPciOrId = "C-4378__s-B1"
                    default:
                        break
                    }
                }
            }
            if chipSubdirFromPciOrId == nil, (line.contains("\"apple,brcm-chip\"") || line.contains("\"chip-id\"")) {
                if let chipStr = extractStringOrHexASCIIValue(from: line, key: line.contains("\"apple,brcm-chip\"") ? "apple,brcm-chip" : "chip-id")?.lowercased() {
                    if chipStr.contains("4388") {
                        chipSubdirFromPciOrId = "C-4388__s-C2"
                    } else if chipStr.contains("4387") {
                        chipSubdirFromPciOrId = "C-4387__s-C2"
                    } else if chipStr.contains("4378") {
                        chipSubdirFromPciOrId = "C-4378__s-B1"
                    }
                }
                if chipSubdirFromPciOrId == nil,
                   let chipNum = extractUInt32Property(from: line, key: line.contains("\"apple,brcm-chip\"") ? "apple,brcm-chip" : "chip-id") {
                    if chipNum == 0x4388 {
                        chipSubdirFromPciOrId = "C-4388__s-C2"
                    } else if chipNum == 0x4387 {
                        chipSubdirFromPciOrId = "C-4387__s-C2"
                    } else if chipNum == 0x4378 {
                        chipSubdirFromPciOrId = "C-4378__s-B1"
                    }
                }
            }
            if chipSubdirFromPciOrId == nil, line.contains("\"subsystem-id\"") {
                if let subId = extractUInt32Property(from: line, key: "subsystem-id") {
                    if subId == 0x4388 {
                        chipSubdirFromPciOrId = "C-4388__s-C2"
                    } else if subId == 0x4387 {
                        chipSubdirFromPciOrId = "C-4387__s-C2"
                    } else if subId == 0x4378 {
                        chipSubdirFromPciOrId = "C-4378__s-B1"
                    }
                }
            }

            // "compatible" = <"J413AP","Mac14,2","AppleARM"> or <"apple,hokkaido","brcm,bcm4387">
            if line.contains("\"compatible\"") {
                let tokens = extractAllQuotedTokensAfterEquals(from: line)
                for tok in tokens {
                    if !compatibleTokens.contains(tok) {
                        compatibleTokens.append(tok)
                    }
                    let low = tok.lowercased()
                    if detectedModel.isEmpty && (tok.hasPrefix("Mac14,") || tok.hasPrefix("Mac15,") || tok.hasPrefix("Mac16,") || tok.hasPrefix("Mac13,")) {
                        detectedModel = tok
                    }
                    if chipSubdirFromCompat == nil {
                        if low.contains("bcm4388") {
                            chipSubdirFromCompat = "C-4388__s-C2"
                        } else if low.contains("bcm4387") {
                            chipSubdirFromCompat = "C-4387__s-C2"
                        } else if low.contains("bcm4378") {
                            chipSubdirFromCompat = "C-4378__s-B1"
                        }
                    }
                }
            }

            // "module-instance" = <"hokkaido"> or "module-instance" = <686f6b6b6169646f00>
            if moduleInstance.isEmpty, line.contains("\"module-instance\"") {
                if let parsed = extractStringOrHexASCIIValue(from: line, key: "module-instance") {
                    let cleaned = sanitizeBoardCodename(parsed)
                    if !cleaned.isEmpty {
                        moduleInstance = cleaned
                    }
                }
            }

            // "brcm,board-type" = <"apple,hokkaido"> or "brcm,board-type" = "apple,snake"
            if brcmBoardType.isEmpty, line.contains("\"brcm,board-type\"") {
                if let parsed = extractStringOrHexASCIIValue(from: line, key: "brcm,board-type") {
                    let cleaned = sanitizeBoardCodename(parsed)
                    if !cleaned.isEmpty {
                        brcmBoardType = cleaned
                    }
                }
            }

            // "wifi-antenna-sku-info" = <01000000000000005830000000000000> or <"X0">
            if antennaSku.isEmpty, line.contains("\"wifi-antenna-sku-info\"") {
                if let sku = parseAntennaSku(fromLine: line) {
                    antennaSku = sku
                }
            }
        }

        // Resolve boardId from compatible tokens first, then hw.model
        let boardId = resolveBoardId(hwModel: detectedModel, compatibleTokens: compatibleTokens)
        if detectedModel.isEmpty {
            if boardId == "j413" {
                detectedModel = "Mac14,2"
            } else if boardId == "j415" {
                detectedModel = "Mac14,15"
            } else if boardId == "j616" {
                detectedModel = "Mac16,5"
            } else if boardId == "j614" {
                detectedModel = "Mac16,6"
            } else if boardId == "j575" {
                detectedModel = "Mac16,9"
            } else if boardId == "j604" {
                detectedModel = "Mac16,1"
            } else if boardId == "j623" {
                detectedModel = "Mac16,2"
            } else if boardId == "j624" {
                detectedModel = "Mac16,3"
            } else if boardId == "j773" {
                detectedModel = "Mac16,10"
            } else if boardId == "j713" || boardId == "j613" {
                detectedModel = "Mac16,12"
            } else if boardId == "j715" || boardId == "j615" {
                detectedModel = "Mac16,13"
            } else {
                detectedModel = "Unknown"
            }
        }

        // Resolve chip subdir: PCI device-id / IOName / apple,brcm-chip / subsystem-id wins over
        // legacy "wlan-pcie,bcm4387" compatible string; M3/M4 models default to BCM4388 C2.
        let wifiChipSubdir: String
        if let explicit = chipSubdirFromPciOrId {
            wifiChipSubdir = explicit
        } else if detectedModel.hasPrefix("Mac15,") || detectedModel.hasPrefix("Mac16,") {
            wifiChipSubdir = "C-4388__s-C2"
        } else if let compat = chipSubdirFromCompat {
            wifiChipSubdir = compat
        } else {
            wifiChipSubdir = "C-4387__s-C2"
        }

        // Resolve WLAN board codename strictly dynamically:
        // Priority: brcm,board-type -> module-instance -> apple,<board> in compatible -> boardId default
        // NEVER hardcoded "maldives" for J413/J415!
        var resolvedBoard = ""
        if !brcmBoardType.isEmpty {
            resolvedBoard = brcmBoardType
        } else if !moduleInstance.isEmpty {
            resolvedBoard = moduleInstance
        } else {
            for tok in compatibleTokens {
                let low = tok.lowercased()
                if low.hasPrefix("apple,"), !low.contains("arm") {
                    let candidate = sanitizeBoardCodename(String(low.dropFirst("apple,".count)))
                    if !candidate.isEmpty && candidate != "t8112" && candidate != "t8103" &&
                       candidate != "t8132" && candidate != "t6040" && candidate != "t6041" {
                        resolvedBoard = candidate
                        break
                    }
                }
            }
        }
        if resolvedBoard.isEmpty {
            switch boardId {
            case "j413":
                resolvedBoard = "hokkaido"
            case "j415":
                resolvedBoard = "snake"
            case "j616", "j614":
                resolvedBoard = "hostomel"
            case "j604", "j613", "j713":
                resolvedBoard = "bali"
            case "j615", "j715":
                resolvedBoard = "kos"
            case "j623", "j624":
                resolvedBoard = "kyiv"
            case "j773":
                resolvedBoard = "kahului"
            case "j575":
                resolvedBoard = "kaikoura"
            default:
                resolvedBoard = wifiChipSubdir.contains("4388") ? "hostomel" : "hokkaido"
            }
        }

        return IODeviceTreeIdentity(
            hwModel: detectedModel,
            boardId: boardId,
            wlanBoardCodename: resolvedBoard,
            antennaSku: antennaSku,
            wifiChipSubdir: wifiChipSubdir,
            compatibleTokens: compatibleTokens
        )
    }

    private static func resolveBoardId(hwModel: String, compatibleTokens: [String]) -> String {
        for tok in compatibleTokens {
            let low = tok.lowercased()
            if low.hasPrefix("j413") { return "j413" }
            if low.hasPrefix("j415") { return "j415" }
            if low.hasPrefix("j493") { return "j493" }
            if low.hasPrefix("j473") { return "j473" }
            if low.hasPrefix("j616") { return "j616" }
            if low.hasPrefix("j614") { return "j614" }
            if low.hasPrefix("j613") { return "j613" }
            if low.hasPrefix("j615") { return "j615" }
            if low.hasPrefix("j604") { return "j604" }
            if low.hasPrefix("j713") { return "j713" }
            if low.hasPrefix("j715") { return "j715" }
            if low.hasPrefix("j575") { return "j575" }
            if low.hasPrefix("j623") { return "j623" }
            if low.hasPrefix("j624") { return "j624" }
            if low.hasPrefix("j773") { return "j773" }
        }
        switch hwModel {
        case "Mac14,2": return "j413"
        case "Mac14,15": return "j415"
        case "Mac14,7": return "j493"
        case "Mac14,12": return "j473"
        case "Mac16,1": return "j604"
        case "Mac16,2": return "j623"
        case "Mac16,3": return "j624"
        case "Mac16,5", "Mac16,7": return "j616"
        case "Mac16,6", "Mac16,8": return "j614"
        case "Mac16,9": return "j575"
        case "Mac16,10", "Mac16,11": return "j773"
        case "Mac16,12": return "j713"
        case "Mac16,13": return "j715"
        default:
            if let range = compatibleTokens.first(where: { $0.lowercased().hasPrefix("j") && $0.count >= 4 }) {
                let cleaned = range.lowercased().replacingOccurrences(of: "ap", with: "").replacingOccurrences(of: "cap", with: "")
                if !cleaned.isEmpty { return cleaned }
            }
            return "j413"
        }
    }

    private static func extractUInt32Property(from line: String, key: String) -> UInt32? {
        guard line.contains("\"\(key)\""), let eqIdx = line.firstIndex(of: "=") else { return nil }
        let rhs = String(line[line.index(after: eqIdx)...])
        if let hex = extractAngleBracketHex(from: rhs), let raw = decodeHexBytes(hex) {
            if raw.count >= 4 {
                return UInt32(raw[0]) | (UInt32(raw[1]) << 8) | (UInt32(raw[2]) << 16) | (UInt32(raw[3]) << 24)
            }
            if raw.count == 2 {
                return (UInt32(raw[0]) << 8) | UInt32(raw[1])
            }
        }
        let trimmed = rhs.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.hasPrefix("0x") || trimmed.hasPrefix("0X") {
            return UInt32(trimmed.dropFirst(2), radix: 16)
        }
        return UInt32(trimmed)
    }

    private static func sanitizeBoardCodename(_ raw: String) -> String {
        var s = raw.trimmingCharacters(in: CharacterSet.whitespacesAndNewlines.union(CharacterSet(charactersIn: "\"<>")))
            .lowercased()
        if s.hasPrefix("apple,") {
            s = String(s.dropFirst("apple,".count))
        }
        if let dash = s.firstIndex(of: "-") {
            // Strip optional SKU suffix if board-type already included it (e.g. "hokkaido-x0")
            let prefix = String(s[..<dash])
            if !prefix.isEmpty {
                s = prefix
            }
        }
        let filtered = s.filter { $0.isLetter || $0.isNumber || $0 == "_" }
        return filtered
    }

    private static func extractAllQuotedTokensAfterEquals(from line: String) -> [String] {
        guard let eqIdx = line.firstIndex(of: "=") else { return [] }
        let rhs = String(line[line.index(after: eqIdx)...])
        guard let regex = try? NSRegularExpression(pattern: #""([^"]+)""#) else { return [] }
        let ns = rhs as NSString
        let matches = regex.matches(in: rhs, range: NSRange(location: 0, length: ns.length))
        return matches.compactMap { match -> String? in
            guard match.numberOfRanges >= 2 else { return nil }
            return ns.substring(with: match.range(at: 1))
        }
    }

    private static func extractFirstQuotedOrAngleToken(from line: String, key: String) -> String? {
        guard line.contains("\"\(key)\"") else { return nil }
        return extractAllQuotedTokensAfterEquals(from: line).first
    }

    private static func extractStringOrHexASCIIValue(from line: String, key: String) -> String? {
        guard line.contains("\"\(key)\"") else { return nil }
        if let quoted = extractAllQuotedTokensAfterEquals(from: line).first, !quoted.isEmpty {
            return quoted
        }
        guard let eqIdx = line.firstIndex(of: "=") else { return nil }
        let rhs = String(line[line.index(after: eqIdx)...])
        if let hex = extractAngleBracketHex(from: rhs), let decoded = decodeHexBytes(hex) {
            let printable = decoded.prefix { $0 >= 0x20 && $0 <= 0x7E }
            if let str = String(data: printable, encoding: .ascii), !str.isEmpty {
                return str
            }
        }
        return nil
    }

    private static func parseAntennaSku(fromLine line: String) -> String? {
        if let quoted = extractAllQuotedTokensAfterEquals(from: line).first {
            let trimmed = quoted.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
            if trimmed.range(of: #"^[A-Z][0-9A-Z]{0,3}$"#, options: .regularExpression) != nil {
                return trimmed
            }
        }
        guard let eqIdx = line.firstIndex(of: "=") else { return nil }
        let rhs = String(line[line.index(after: eqIdx)...])
        guard let hex = extractAngleBracketHex(from: rhs), let raw = decodeHexBytes(hex) else {
            return nil
        }
        // Apple encodes wifi-antenna-sku-info as 16-byte struct with ASCII SKU at offset 8 (e.g. 5833 = "X3", 5830 = "X0", 4944 = "ID")
        let asciiStr = String(bytes: raw.map { ($0 >= 0x20 && $0 <= 0x7E) ? $0 : 0x20 }, encoding: .ascii) ?? ""
        let tokens = asciiStr.split(separator: " ").map(String.init)
        for tok in tokens {
            let up = tok.uppercased()
            if up.range(of: #"^[A-Z][0-9A-Z]$"#, options: .regularExpression) != nil {
                return up
            }
        }
        return nil
    }

    private static func extractAngleBracketHex(from text: String) -> String? {
        guard let lt = text.firstIndex(of: "<"), let gt = text.firstIndex(of: ">"), lt < gt else {
            return nil
        }
        let inner = String(text[text.index(after: lt)..<gt]).replacingOccurrences(of: " ", with: "")
        guard !inner.isEmpty, inner.count % 2 == 0,
              inner.allSatisfy({ $0.isHexDigit }) else {
            return nil
        }
        return inner
    }

    private static func decodeHexBytes(_ hex: String) -> Data? {
        var data = Data(capacity: hex.count / 2)
        var idx = hex.startIndex
        while idx < hex.endIndex {
            let next = hex.index(idx, offsetBy: 2)
            guard let byte = UInt8(hex[idx..<next], radix: 16) else { return nil }
            data.append(byte)
            idx = next
        }
        return data
    }

    // MARK: - Local Read-Only Firmware Discovery (macOS Native + Canonical Asahi Names)

    public static func discoverLocalFirmware(
        identity: IODeviceTreeIdentity,
        searchRoots: [URL] = VendorFirmwareExtractor.defaultSearchRoots
    ) -> VendorFirmwareDiscovery {
        let board = identity.wlanBoardCodename.lowercased()
        let sku = identity.antennaSku.lowercased()
        let boardId = identity.boardId.lowercased()
        let chipSubdirLower = identity.wifiChipSubdir.lowercased()
        let chipTag = identity.chipFamilyTag
        let chipNum = identity.chipNumericId

        var allFiles: [URL] = []
        var seen: Set<String> = []
        for root in searchRoots {
            let isPreboot = root.path.lowercased().contains("preboot")
            let maxDepth = isPreboot ? 6 : 3
            let prune = isPreboot ? prebootPruneDirNames : []
            for file in boundedReadOnlyWalk(root: root, maxDepth: maxDepth, pruneDirNames: prune) {
                let p = file.standardizedFileURL.path
                if !seen.contains(p) {
                    seen.insert(p)
                    allFiles.append(file)
                }
            }
        }

        func scoreWifiFile(_ url: URL, allowedExts: Set<String>) -> Int? {
            let ext = url.pathExtension.lowercased()
            guard allowedExts.contains(ext) else { return nil }
            let name = url.lastPathComponent.lowercased()
            let full = url.path.lowercased()

            // Exclude bluetooth files from Wi-Fi candidates
            if full.contains("/bluetooth/") || name.hasPrefix("brcmbt") ||
               name.hasPrefix("bcm4387c2_") || name.hasPrefix("bcm4388") || name.hasPrefix("bcm4378") {
                return nil
            }
            // Require matching board codename (NEVER silently grab unrelated board like maldives when board is hokkaido!)
            guard name.contains(board) else { return nil }

            // Avoid matching a different Broadcom chip generation when both exist
            for other in ["4378", "4387", "4388"] where other != chipNum {
                if full.contains("c-\(other)") || name.contains(other) {
                    return nil
                }
            }

            // Check chip directory / name match
            let chipMatch = full.contains(chipSubdirLower) || name.contains(chipTag) || name.contains(chipNum) || full.contains("/wifi/")
            guard chipMatch else { return nil }

            var score = 100
            if full.contains(chipSubdirLower) { score += 50 }
            if name.contains("apple,\(board)") { score += 40 }
            if !sku.isEmpty {
                if name.contains("\(board)-\(sku)") || name.contains("\(board)_\(sku)") {
                    score += 60
                } else if name.range(of: "\(board)-[a-z0-9]{2}", options: .regularExpression) != nil {
                    // Penalize mismatched SKU when exact SKU is known
                    score -= 40
                }
            } else {
                // No SKU known -> prefer base board blob (e.g. hokkaido.trx) over regional SKU
                if name == "\(board).\(ext)" || name == "brcmfmac\(chipTag)-pcie.apple,\(board).\(ext)" {
                    score += 25
                }
            }
            if ext == "bin" || ext == "trx" { score += 5 }
            return score
        }

        func bestMatch(_ scorer: (URL) -> Int?) -> String? {
            var best: (score: Int, path: String)? = nil
            for file in allFiles {
                guard let score = scorer(file) else { continue }
                let path = file.standardizedFileURL.path
                if best == nil || score > best!.score || (score == best!.score && path < best!.path) {
                    best = (score, path)
                }
            }
            return best?.path
        }

        let wifiBin = bestMatch { scoreWifiFile($0, allowedExts: ["trx", "bin"]) }
        let wifiNvram = bestMatch { scoreWifiFile($0, allowedExts: ["txt"]) }
        let wifiClmb = bestMatch { scoreWifiFile($0, allowedExts: ["clmb"]) }
        let wifiTxcap = bestMatch { scoreWifiFile($0, allowedExts: ["txcb", "txcap_blob"]) }

        let btPtb = bestMatch { url -> Int? in
            let ext = url.pathExtension.lowercased()
            guard ext == "ptb" else { return nil }
            let name = url.lastPathComponent.lowercased()
            let full = url.path.lowercased()
            guard name.contains(board) else { return nil }
            for other in ["4378", "4387", "4388"] where other != chipNum {
                if name.contains(other) {
                    return nil
                }
            }
            guard name.contains(chipTag) || name.contains(chipNum) || full.contains("/bluetooth/") || full.contains("/wifi/") else {
                return nil
            }
            var score = 100
            if name.contains("apple,\(board)") { score += 40 }
            if !sku.isEmpty && name.contains("\(board)-\(sku)") { score += 50 }
            if name.contains(chipTag) { score += 20 } else if name.contains(chipNum) { score += 10 }
            return score
        }

        let btFw = bestMatch { url -> Int? in
            let ext = url.pathExtension.lowercased()
            guard ext == "bin" || ext == "hcd" else { return nil }
            let name = url.lastPathComponent.lowercased()
            let full = url.path.lowercased()
            for other in ["4378", "4387", "4388"] where other != chipNum {
                if name.contains(other) {
                    return nil
                }
            }
            let isBt = full.contains("/bluetooth/") || name.hasPrefix("brcmbt") ||
                       name.hasPrefix("bcm\(chipTag)") || name.hasPrefix("bcm\(chipNum)")
            guard isBt, name.contains(board) else { return nil }
            var score = 100
            if name.contains(chipTag) { score += 30 } else if name.contains(chipNum) { score += 15 }
            if !sku.isEmpty && name.contains("\(board)-\(sku)") { score += 40 }
            if ext == "hcd" { score += 5 }
            return score
        }

        // Trackpad MTP firmware: /System/Volumes/Preboot/.../usr/standalone/firmware/tpmtfw-<boardId>.bin
        var tpmtBoardAliases: [String] = [boardId]
        if boardId == "j713" { tpmtBoardAliases.append("j613") }
        if boardId == "j715" { tpmtBoardAliases.append("j615") }
        let expectedTpmtName = "tpmtfw-\(boardId).bin"
        let tpmtFw = bestMatch { url -> Int? in
            guard url.pathExtension.lowercased() == "bin" else { return nil }
            let name = url.lastPathComponent.lowercased()
            let full = url.path.lowercased()
            let matchedBoard = tpmtBoardAliases.contains { name.contains($0) }
            guard name == expectedTpmtName || (name.contains("tpmtfw") && matchedBoard) else {
                return nil
            }
            var score = 100
            if name == expectedTpmtName { score += 60 }
            if full.contains("usr/standalone/firmware") { score += 40 }
            if full.contains("preboot") { score += 20 }
            return score
        }

        // AppleISP camera firmware & setfile from Preboot
        let expectedSocTag: String = {
            if ["j616", "j614", "j575"].contains(boardId) { return "t6041" }
            if ["j613", "j615", "j604", "j713", "j715", "j623", "j624", "j773"].contains(boardId) { return "t8132" }
            return "t8112"
        }()
        let ispFw = bestMatch { url -> Int? in
            let ext = url.pathExtension.lowercased()
            guard ["im4p", "bin", "fw"].contains(ext) else { return nil }
            let name = url.lastPathComponent.lowercased()
            let full = url.path.lowercased()
            guard !full.contains("mcdp29xx") else { return nil }
            guard !name.contains("setfile") && !name.contains("tpmtfw") else { return nil }
            let isIsp = full.contains("isp_bni") || full.contains("/isp/") || name.contains("appleisp") || name.contains("isp-fw") || name.contains("isp_fw")
            guard isIsp else { return nil }
            var score = 80
            if name.contains(boardId) || name.contains(expectedSocTag) { score += 50 }
            if expectedSocTag == "t6041" && name.contains("t6040") { score += 40 }
            if full.contains("isp_bni") { score += 30 }
            if ext == "im4p" { score += 10 }
            return score
        }

        let ispSetfile = bestMatch { url -> Int? in
            let ext = url.pathExtension.lowercased()
            guard ["bin", "setfile", "cal", "dat"].contains(ext) else { return nil }
            let name = url.lastPathComponent.lowercased()
            let full = url.path.lowercased()
            guard !full.contains("mcdp29xx") else { return nil }
            let isRawBoardSetfile: Bool = {
                if ext != "dat" { return false }
                if boardId == "j413" && name.hasPrefix("isp_1921_") { return true }
                if boardId == "j415" && name.hasPrefix("isp_1922_") { return true }
                return name.hasPrefix("isp_") && (full.contains("/isp/") || full.contains("/apple/"))
            }()
            guard name.contains("setfile") || ext == "setfile" || isRawBoardSetfile else { return nil }
            var score = 80
            if name.contains(boardId) || name.contains(expectedSocTag) { score += 60 }
            if boardId == "j413" && name.hasPrefix("isp_1921_") { score += 55 }
            if boardId == "j415" && name.hasPrefix("isp_1922_") { score += 55 }
            if full.contains("isp") || name.contains("isp") { score += 20 }
            return score
        }

        var missing: [String] = []
        if wifiBin == nil { missing.append("\(identity.canonicalWifiPrefix).bin") }
        if wifiNvram == nil { missing.append("\(identity.canonicalWifiPrefix).txt") }
        if wifiClmb == nil { missing.append("\(identity.canonicalWifiPrefix).clmb") }
        if wifiTxcap == nil { missing.append("\(identity.canonicalWifiPrefix).txcap_blob") }
        if btPtb == nil { missing.append("\(identity.canonicalBtPrefix).ptb") }
        if tpmtFw == nil { missing.append(expectedTpmtName) }
        if ispFw == nil { missing.append("AppleFirmware/isp/isp-fw.bin") }
        if ispSetfile == nil { missing.append("AppleFirmware/isp/\(identity.ispSetfileName)") }

        return VendorFirmwareDiscovery(
            identity: identity,
            wifiBinPath: wifiBin,
            wifiNvramPath: wifiNvram,
            wifiClmbPath: wifiClmb,
            wifiTxcapPath: wifiTxcap,
            btPtbPath: btPtb,
            btFirmwarePath: btFw,
            tpmtFirmwarePath: tpmtFw,
            ispFirmwarePath: ispFw,
            ispSetfilePath: ispSetfile,
            missingOptional: missing
        )
    }

    // MARK: - Safe Local Extraction (Never Modifies System/Preboot)

    public static func validateSafeOutputDirectory(_ url: URL) throws {
        let rawPath = url.path.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !rawPath.isEmpty, rawPath.hasPrefix("/") else {
            throw VendorFirmwareError.unsafeOutputPath("Путь должен быть абсолютным.")
        }
        if rawPath == "/" || rawPath == "/tmp" || rawPath == "/private/tmp" || rawPath == "/Volumes" {
            throw VendorFirmwareError.unsafeOutputPath("Запрещена запись в корневой каталог \(rawPath).")
        }
        if rawPath.contains("/../") || rawPath.hasSuffix("/..") {
            throw VendorFirmwareError.unsafeOutputPath("Обнаружен path traversal (..).")
        }
        let stdPath = url.standardizedFileURL.path
        for prefix in forbiddenOutputPrefixes {
            if stdPath == prefix || stdPath.hasPrefix(prefix + "/") {
                throw VendorFirmwareError.unsafeOutputPath("Запрещена запись в защищённый каталог \(prefix).")
            }
        }
        if stdPath.contains("/source/") || stdPath.hasSuffix("/source") {
            throw VendorFirmwareError.unsafeOutputPath("Запрещена запись в read-only каталог source/.")
        }
        let fm = FileManager.default
        if fm.fileExists(atPath: stdPath),
           let attrs = try? fm.attributesOfItem(atPath: stdPath),
           (attrs[.type] as? FileAttributeType) == .typeSymbolicLink {
            throw VendorFirmwareError.unsafeOutputPath("Целевой путь не может быть символической ссылкой.")
        }
    }

    public static func extractLocalVendorFirmware(
        identity: IODeviceTreeIdentity,
        to outputDirectory: URL,
        searchRoots: [URL] = VendorFirmwareExtractor.defaultSearchRoots,
        dryRun: Bool = false
    ) throws -> VendorFirmwareManifest {
        try validateSafeOutputDirectory(outputDirectory)
        let discovery = discoverLocalFirmware(identity: identity, searchRoots: searchRoots)
        let fm = FileManager.default

        var entries: [VendorFirmwareFileEntry] = []

        func stageFile(
            category: String,
            sourcePath: String?,
            primaryRelPath: String,
            aliases: [String] = []
        ) throws {
            guard let src = sourcePath else { return }
            let srcURL = URL(fileURLWithPath: src)
            guard let data = try? Data(contentsOf: srcURL) else {
                throw VendorFirmwareError.readFailed(src)
            }
            let sha = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
            entries.append(VendorFirmwareFileEntry(
                category: category,
                sourcePath: src,
                stagedRelativePath: primaryRelPath,
                aliasRelativePaths: aliases,
                sizeBytes: UInt64(data.count),
                sha256: sha
            ))

            if !dryRun {
                let targets = [primaryRelPath] + aliases
                for rel in targets {
                    let dst = outputDirectory.appendingPathComponent(rel)
                    try fm.createDirectory(at: dst.deletingLastPathComponent(), withIntermediateDirectories: true)
                    try data.write(to: dst, options: .atomic)
                }
            }
        }

        let wifiPrefix = identity.canonicalWifiPrefix
        let btPrefix = identity.canonicalBtPrefix
        let boardId = identity.boardId.lowercased()
        let board = identity.wlanBoardCodename.lowercased()
        let chipTag = identity.chipFamilyTag
        let hasSku = !identity.antennaSku.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty

        var wifiBinAliases = [
            "brcm/brcmfmac\(chipTag)-pcie.bin",
            "brcm/brcmfmac\(chipTag)-pcie.trx",
            "AppleFirmware/brcmfmac\(chipTag)-pcie.trx"
        ]
        var wifiNvramAliases = [
            "brcm/brcmfmac\(chipTag)-pcie.txt",
            "AppleFirmware/brcmfmac\(chipTag)-pcie.txt"
        ]
        var wifiClmbAliases = [
            "brcm/brcmfmac\(chipTag)-pcie.clmb",
            "brcm/brcmfmac\(chipTag)-pcie.clm_blob"
        ]
        var wifiTxcapAliases = [
            "brcm/brcmfmac\(chipTag)-pcie.txcb",
            "brcm/brcmfmac\(chipTag)-pcie.txcap_blob"
        ]
        if hasSku {
            wifiBinAliases.insert("brcm/brcmfmac\(chipTag)-pcie.apple,\(board).bin", at: 0)
            wifiBinAliases.insert("brcm/brcmfmac\(chipTag)-pcie.apple,\(board).trx", at: 1)
            wifiNvramAliases.insert("brcm/brcmfmac\(chipTag)-pcie.apple,\(board).txt", at: 0)
            wifiClmbAliases.insert("brcm/brcmfmac\(chipTag)-pcie.apple,\(board).clmb", at: 0)
            wifiTxcapAliases.insert("brcm/brcmfmac\(chipTag)-pcie.apple,\(board).txcap_blob", at: 0)
        }

        try stageFile(
            category: "wifi",
            sourcePath: discovery.wifiBinPath,
            primaryRelPath: "brcm/\(wifiPrefix).bin",
            aliases: wifiBinAliases
        )
        try stageFile(
            category: "wifi",
            sourcePath: discovery.wifiNvramPath,
            primaryRelPath: "brcm/\(wifiPrefix).txt",
            aliases: wifiNvramAliases
        )
        try stageFile(
            category: "wifi",
            sourcePath: discovery.wifiClmbPath,
            primaryRelPath: "brcm/\(wifiPrefix).clmb",
            aliases: wifiClmbAliases
        )
        try stageFile(
            category: "wifi",
            sourcePath: discovery.wifiTxcapPath,
            primaryRelPath: "brcm/\(wifiPrefix).txcap_blob",
            aliases: wifiTxcapAliases
        )

        var btPtbAliases = [
            "brcm/brcmbt\(chipTag)-pcie.ptb",
            "brcm/brcmbt\(chipTag)-apple,\(board)-u.ptb",
            "brcm/brcmbt\(chipTag)-apple,\(board).ptb",
            "brcm/brcmfmac\(chipTag)-pcie.ptb"
        ]
        var btFwAliases = [
            "brcm/brcmbt\(chipTag)-pcie.bin",
            "brcm/brcmbt\(chipTag)-apple,\(board)-u.bin",
            "brcm/brcmbt\(chipTag)-apple,\(board).bin",
            "brcm/brcmfmac\(chipTag)-pcie.hcd"
        ]
        if chipTag == "4387c2" && board != "hokkaido" {
            btPtbAliases.append("brcm/brcmbt4387c2-apple,hokkaido-u.ptb")
            btPtbAliases.append("brcm/brcmbt4387c2-apple,hokkaido.ptb")
            btFwAliases.append("brcm/brcmbt4387c2-apple,hokkaido-u.bin")
            btFwAliases.append("brcm/brcmbt4387c2-apple,hokkaido.bin")
        }

        try stageFile(
            category: "bluetooth",
            sourcePath: discovery.btPtbPath,
            primaryRelPath: "brcm/\(btPrefix).ptb",
            aliases: btPtbAliases
        )
        try stageFile(
            category: "bluetooth",
            sourcePath: discovery.btFirmwarePath,
            primaryRelPath: "brcm/\(btPrefix).bin",
            aliases: btFwAliases
        )

        let tpmtRelPath = discovery.tpmtFirmwarePath != nil ? "\(boardId)-vendorfw/\(identity.tpmtFirmwareFileName)" : nil
        if let tpmtRelPath {
            var tpmtAliases: [String] = []
            if boardId == "j713" {
                tpmtAliases.append("\(boardId)-vendorfw/tpmtfw-j613.bin")
            } else if boardId == "j715" {
                tpmtAliases.append("\(boardId)-vendorfw/tpmtfw-j615.bin")
            }
            try stageFile(
                category: "mtp",
                sourcePath: discovery.tpmtFirmwarePath,
                primaryRelPath: tpmtRelPath,
                aliases: tpmtAliases
            )
        }
        try stageFile(
            category: "isp",
            sourcePath: discovery.ispFirmwarePath,
            primaryRelPath: "AppleFirmware/isp/isp-fw.bin"
        )
        var ispSetfileAliases: [String] = []
        if identity.ispSetfileName != "isp-setfile-j413.bin" && (boardId == "j415" || boardId == "j413") {
            // AppleCamera.sys on T8112 probes isp-setfile-j413.bin first on both 13" (J413) and 15" (J415) M2 Air
            ispSetfileAliases.append("AppleFirmware/isp/isp-setfile-j413.bin")
        }
        if identity.ispSetfileName != "isp-setfile-j613.bin" && ["j604", "j615", "j713", "j715"].contains(boardId) {
            // AppleCamera.sys on T8132 probes isp-setfile-j613.bin
            ispSetfileAliases.append("AppleFirmware/isp/isp-setfile-j613.bin")
        }
        if identity.ispSetfileName != "isp-setfile-j616.bin" && boardId == "j614" {
            // AppleCamera.sys on T6041 probes isp-setfile-j616.bin
            ispSetfileAliases.append("AppleFirmware/isp/isp-setfile-j616.bin")
        }
        if let rawSetfilePath = discovery.ispSetfilePath {
            let origName = URL(fileURLWithPath: rawSetfilePath).lastPathComponent
            if origName.lowercased().hasSuffix(".dat") {
                ispSetfileAliases.append("AppleFirmware/isp/raw/\(origName)")
            }
        }
        try stageFile(
            category: "isp",
            sourcePath: discovery.ispSetfilePath,
            primaryRelPath: "AppleFirmware/isp/\(identity.ispSetfileName)",
            aliases: ispSetfileAliases
        )

        let manifest = VendorFirmwareManifest(
            schemaVersion: 2,
            extractedLocally: true,
            redistributedAppleBlobs: false,
            generatedAt: Date(),
            identity: identity,
            outputDirectory: outputDirectory.standardizedFileURL.path,
            extractedTpmtFirmwareRelativePath: tpmtRelPath,
            files: entries,
            missingOptional: discovery.missingOptional
        )

        if !dryRun {
            try fm.createDirectory(at: outputDirectory, withIntermediateDirectories: true)
            let encoder = JSONEncoder()
            encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
            encoder.dateEncodingStrategy = .iso8601
            let manifestData = try encoder.encode(manifest)
            try manifestData.write(
                to: outputDirectory.appendingPathComponent("vendorfw_manifest.json"),
                options: .atomic
            )
        }

        return manifest
    }

    // MARK: - Machine-Specific ASIBOOT0 Pack Command (--mtp-fw & --win-flags 0x001F07FF)

    public static func buildBootPackCommand(
        packerScriptPath: String,
        m1n1Path: String,
        uefiFdPath: String,
        socId: String = "t8112",
        mtpFirmwarePath: String,
        outputBootBinPath: String,
        winFlagsHex: String = VendorFirmwareExtractor.defaultStandaloneWinFlagsHex
    ) -> PlannedCommand {
        PlannedCommand(
            stage: .stageBootStub,
            description: "Сборка персонального загрузчика ASIBOOT0 (\(socId)) с локальной прошивкой MTP и флагами \(winFlagsHex)",
            executable: "/usr/bin/python3",
            arguments: [
                packerScriptPath,
                "--m1n1", m1n1Path,
                "--uefi", uefiFdPath,
                "--soc", socId,
                "--mtp-fw", mtpFirmwarePath,
                "--win-flags", winFlagsHex,
                "--output", outputBootBinPath,
                "--verify"
            ],
            requiresRoot: true,
            destructive: true
        )
    }

    // MARK: - Bounded Read-Only Walk (No Symlink Following)

    private static func boundedReadOnlyWalk(
        root: URL,
        maxDepth: Int,
        pruneDirNames: Set<String>
    ) -> [URL] {
        let fm = FileManager.default
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: root.path, isDirectory: &isDir), isDir.boolValue else {
            return []
        }
        var results: [URL] = []

        func walk(_ dir: URL, depth: Int) {
            guard depth <= maxDepth else { return }
            guard let items = try? fm.contentsOfDirectory(atPath: dir.path).sorted() else { return }
            for name in items {
                if name.hasPrefix(".") { continue }
                let child = dir.appendingPathComponent(name)
                guard let attrs = try? fm.attributesOfItem(atPath: child.path),
                      let ftype = attrs[.type] as? FileAttributeType else {
                    continue
                }
                if ftype == .typeSymbolicLink {
                    continue
                } else if ftype == .typeRegular {
                    results.append(child)
                } else if ftype == .typeDirectory {
                    if depth < maxDepth && !pruneDirNames.contains(name.lowercased()) {
                        walk(child, depth: depth + 1)
                    }
                }
            }
        }

        walk(root, depth: 0)
        return results
    }
}
