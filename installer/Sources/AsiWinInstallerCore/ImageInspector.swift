import CryptoKit
import Foundation

public struct BootBinValidation: Equatable, Sendable {
    public let isValid: Bool
    public let magicOffset: Int?
    public let headerSize: Int?
    public let embeddedSoC: String?
    public let sha256Prefix: String?
    public let summary: String

    public init(
        isValid: Bool,
        magicOffset: Int?,
        headerSize: Int?,
        embeddedSoC: String?,
        sha256Prefix: String?,
        summary: String
    ) {
        self.isValid = isValid
        self.magicOffset = magicOffset
        self.headerSize = headerSize
        self.embeddedSoC = embeddedSoC
        self.sha256Prefix = sha256Prefix
        self.summary = summary
    }
}

public enum ImageInspector {
    private static let fastHashChunkBytes = 4 * 1024 * 1024 // 4 MiB
    private static let minDiscoveredImageBytes: UInt64 = 50 * 1024 * 1024 // 50 MiB
    private static let asibootMagic = Data("ASIBOOT0".utf8)

    // MARK: - ASIBOOT0 Validation

    public static func validateBootBin(at url: URL) -> BootBinValidation {
        let fm = FileManager.default
        guard fm.fileExists(atPath: url.path) else {
            return BootBinValidation(
                isValid: false,
                magicOffset: nil,
                headerSize: nil,
                embeddedSoC: nil,
                sha256Prefix: nil,
                summary: "Файл загрузчика не найден: \(url.lastPathComponent)"
            )
        }

        do {
            let attrs = try fm.attributesOfItem(atPath: url.path)
            let size = (attrs[.size] as? NSNumber)?.intValue ?? 0
            guard size >= 16 && size <= 64 * 1024 * 1024 else {
                return BootBinValidation(
                    isValid: false,
                    magicOffset: nil,
                    headerSize: nil,
                    embeddedSoC: nil,
                    sha256Prefix: nil,
                    summary: "Некорректный размер загрузчика (\(size) байт)"
                )
            }

            let data = try Data(contentsOf: url, options: .mappedIfSafe)
            let digest = SHA256.hash(data: data)
            let shaPrefix = digest.prefix(8).map { String(format: "%02x", $0) }.joined()

            // Scan all occurrences of ASIBOOT0 magic: m1n1.bin .rodata itself contains
            // the literal string "ASIBOOT0" (for standalone ASIBOOT0 boot parsing), so
            // skip unaligned string literals and locate the real manifest header
            // (16 KiB-aligned in full boot.bin, or at offset 0 in synthetic unit fixtures).
            var firstMatchOffset: Int? = nil
            var firstHeaderSize: Int? = nil
            var validOffset: Int? = nil
            var validHeaderSize: Int? = nil

            var searchStart = data.startIndex
            while searchStart < data.endIndex,
                  let range = data.range(of: asibootMagic, in: searchStart..<data.endIndex) {
                let candidateOffset = range.lowerBound
                var candidateHdr: Int? = nil
                var candidateVersion: Int? = nil
                if candidateOffset + 12 <= data.count {
                    candidateVersion = Int(data[candidateOffset + 8]) | (Int(data[candidateOffset + 9]) << 8)
                    candidateHdr = Int(data[candidateOffset + 10]) | (Int(data[candidateOffset + 11]) << 8)
                }
                if firstMatchOffset == nil {
                    firstMatchOffset = candidateOffset
                    firstHeaderSize = candidateHdr
                }
                if let hdr = candidateHdr,
                   (candidateVersion == nil || candidateVersion == 1),
                   hdr >= 32 && hdr <= 4096,
                   (candidateOffset + hdr <= data.count || data.count >= 64) {
                    let isAligned = (candidateOffset % 16384 == 0)
                    if isAligned || validOffset == nil {
                        validOffset = candidateOffset
                        validHeaderSize = hdr
                        if isAligned {
                            break
                        }
                    }
                }
                searchStart = range.lowerBound + 1
            }

            guard let matchedOffset = validOffset ?? firstMatchOffset else {
                return BootBinValidation(
                    isValid: false,
                    magicOffset: nil,
                    headerSize: nil,
                    embeddedSoC: nil,
                    sha256Prefix: shaPrefix,
                    summary: "Сигнатура ASIBOOT0 не найдена в \(url.lastPathComponent)"
                )
            }

            let offset = matchedOffset
            let headerSize = validHeaderSize ?? firstHeaderSize
            let headerValid = (validOffset != nil)

            var embeddedSoC: String? = nil
            if offset + 36 <= data.count {
                let socSlice = data[(offset + 20)..<(offset + 36)]
                let trimmed = socSlice.prefix { $0 != 0 }
                if !trimmed.isEmpty,
                   let str = String(data: trimmed, encoding: .ascii),
                   str.allSatisfy({ $0.isLetter || $0.isNumber || $0 == "_" || $0 == "-" }) {
                    embeddedSoC = str
                }
            }

            guard headerValid else {
                return BootBinValidation(
                    isValid: false,
                    magicOffset: offset,
                    headerSize: headerSize,
                    embeddedSoC: embeddedSoC,
                    sha256Prefix: shaPrefix,
                    summary: "Некорректный размер заголовка ASIBOOT0 (\(headerSize ?? -1) Б) в \(url.lastPathComponent)"
                )
            }

            let socNote = embeddedSoC.map { "\($0), " } ?? ""
            let offHex = String(format: "0x%X", offset)
            let summary = "ASIBOOT0 OK (\(socNote)\(url.lastPathComponent), hdr \(headerSize ?? 0)Б @ \(offHex), sha256:\(shaPrefix)…)"
            return BootBinValidation(
                isValid: true,
                magicOffset: offset,
                headerSize: headerSize,
                embeddedSoC: embeddedSoC,
                sha256Prefix: shaPrefix,
                summary: summary
            )
        } catch {
            return BootBinValidation(
                isValid: false,
                magicOffset: nil,
                headerSize: nil,
                embeddedSoC: nil,
                sha256Prefix: nil,
                summary: "Ошибка чтения \(url.lastPathComponent): \(error.localizedDescription)"
            )
        }
    }

    // MARK: - Windows Image Magic & Metadata Inspection

    public static func inspectImage(at url: URL, wimlibPath: String? = nil) -> WindowsImageInfo {
        let fm = FileManager.default
        let fileName = url.lastPathComponent
        let fileSize: UInt64 = (try? fm.attributesOfItem(atPath: url.path)[.size] as? NSNumber)?.uint64Value ?? 0

        let (kind, magicSummary) = detectMagic(at: url, fileSize: fileSize)
        let shaPrefix = computeFastSHA256Prefix(at: url, fileSize: fileSize)

        var editions: [WimEdition] = []
        var binaryConfirmedARM64 = false
        var binaryConfirmedNonARM64 = false
        var detectedUILang: String? = nil
        var detectedLanguages: [String] = []

        if kind == .wim || kind == .esd {
            // Priority 1: pure-Swift embedded WIM XML metadata (`<ARCH>12</ARCH>` + `<LANGUAGES>/<DEFAULT>`)
            let embeddedEditions = parseWimEmbeddedXML(fromFileAt: url)
            if !embeddedEditions.isEmpty {
                editions = embeddedEditions
            }
            // Priority 2: enrich / fallback with `wimlib-imagex info` if available
            if editions.isEmpty, let wimlib = wimlibPath, fm.isExecutableFile(atPath: wimlib) {
                editions = parseWimEditions(wimPath: url.path, wimlibPath: wimlib)
            }
            if !editions.isEmpty {
                binaryConfirmedARM64 = editions.contains { $0.architecture.uppercased().contains("ARM64") }
                binaryConfirmedNonARM64 = !binaryConfirmedARM64 && editions.contains { !$0.architecture.isEmpty && $0.architecture != "Unknown" }
                detectedUILang = editions.first?.defaultLanguage ?? editions.compactMap(\.defaultLanguage).first
                detectedLanguages = Array(Set(editions.flatMap(\.languages))).sorted()
            }
        } else if kind == .iso {
            let isoMeta = inspectISOBinaryMetadata(at: url)
            if !isoMeta.editions.isEmpty {
                editions = isoMeta.editions
            }
            if let isoArch = isoMeta.architecture?.uppercased() {
                if isoArch == "ARM64" {
                    binaryConfirmedARM64 = true
                } else if isoArch == "X64" || isoArch == "X86" || isoArch == "AMD64" {
                    binaryConfirmedNonARM64 = true
                }
            }
            detectedUILang = isoMeta.defaultLanguage ?? editions.first?.defaultLanguage
            detectedLanguages = !isoMeta.languages.isEmpty ? isoMeta.languages : Array(Set(editions.flatMap(\.languages))).sorted()
        }

        let lowerName = fileName.lowercased()
        let hasArmHint = lowerName.contains("arm64") ||
            lowerName.contains("aarch64") ||
            lowerName.contains("l4-installed") ||
            lowerName.contains("l4-signed") ||
            lowerName == "winram-l4-signed.img"
        let hasX86Hint = lowerName.contains("x64") || lowerName.contains("amd64") || lowerName.contains("x86_64") || lowerName.contains("x86")

        let isARM64: Bool
        if binaryConfirmedARM64 {
            isARM64 = true
        } else if binaryConfirmedNonARM64 {
            isARM64 = false
        } else if hasArmHint && !hasX86Hint {
            isARM64 = true
        } else {
            isARM64 = false
        }

        let isRecommended = isARM64 && (
            (kind == .qcow2 && lowerName.contains("l4-installed")) ||
            (kind == .iso && lowerName.contains("windows11") && (lowerName.contains("arm64") || binaryConfirmedARM64))
        )

        return WindowsImageInfo(
            path: url.path,
            fileName: fileName,
            kind: kind,
            fileSizeBytes: fileSize,
            isARM64Verified: isARM64,
            magicSummary: magicSummary,
            sha256Prefix: shaPrefix,
            editions: editions,
            isRecommended: isRecommended,
            detectedUILanguage: detectedUILang,
            detectedLanguages: detectedLanguages
        )
    }

    public static func detectMagic(at url: URL, fileSize: UInt64) -> (WindowsImageKind, String) {
        guard let handle = try? FileHandle(forReadingFrom: url) else {
            return (.unknown, "Невозможно открыть файл")
        }
        defer { try? handle.close() }

        let headerData = (try? handle.read(upToCount: 65_536)) ?? Data()
        if headerData.count >= 8 {
            // WIM / ESD: "MSWIM\0\0\0" or solid ESD "WLPWM\0\0\0"
            let wimMagic = Data([0x4D, 0x53, 0x57, 0x49, 0x4D, 0x00, 0x00, 0x00])
            let esdMagic = Data([0x57, 0x4C, 0x50, 0x57, 0x4D, 0x00, 0x00, 0x00])
            if headerData.prefix(8) == wimMagic || headerData.prefix(8) == esdMagic {
                if url.pathExtension.lowercased() == "esd" || headerData.prefix(8) == esdMagic {
                    return (.esd, "Windows ESD (MSWIM/LZMS) header OK")
                }
                return (.wim, "MSWIM header OK")
            }
        }

        if headerData.count >= 4 {
            // QCOW2: "QFI\xfb"
            let qcowMagic = Data([0x51, 0x46, 0x49, 0xFB])
            if headerData.prefix(4) == qcowMagic {
                var version: UInt32 = 0
                if headerData.count >= 8 {
                    version = (UInt32(headerData[4]) << 24) |
                              (UInt32(headerData[5]) << 16) |
                              (UInt32(headerData[6]) << 8) |
                              UInt32(headerData[7])
                }
                return (.qcow2, "QCOW2 v\(version) (QFI\\xfb) OK")
            }
        }

        // ISO-9660 ("CD001" at 0x8001) or UDF ("BEA01" / "NSR02" / "NSR03" at 0x8001 / 0x8801 / 0x9001)
        let isoOffsets = [0x8001, 0x8801, 0x9001, 0x9801]
        for off in isoOffsets where headerData.count >= off + 5 {
            let tag = String(data: headerData[off..<(off + 5)], encoding: .ascii)
            if tag == "CD001" {
                return (.iso, "ISO-9660 (CD001 @ 0x\(String(off, radix: 16).uppercased())) OK")
            }
            if tag == "BEA01" || tag == "NSR02" || tag == "NSR03" {
                return (.iso, "UDF ISO (\(tag!) @ 0x\(String(off, radix: 16).uppercased())) OK")
            }
        }

        // Raw IMG: GPT "EFI PART" at 0x200 or 0x1000, or MBR 0x55 0xAA at 0x1FE
        let gptMagic = Data("EFI PART".utf8)
        if headerData.count >= 0x208 && headerData[0x200..<0x208] == gptMagic {
            return (.rawImg, "Raw Disk Image (GPT EFI PART @ 0x200) OK")
        }
        if headerData.count >= 0x1008 && headerData[0x1000..<0x1008] == gptMagic {
            return (.rawImg, "Raw Disk Image (GPT 4K EFI PART @ 0x1000) OK")
        }
        if headerData.count >= 0x200 && headerData[0x1FE] == 0x55 && headerData[0x1FF] == 0xAA {
            return (.rawImg, "Raw Disk Image (MBR 0x55AA) OK")
        }

        return (.unknown, "Сигнатура не распознана (\(fileSize) Б)")
    }

    public static func computeFastSHA256Prefix(at url: URL, fileSize: UInt64) -> String? {
        guard let handle = try? FileHandle(forReadingFrom: url) else { return nil }
        defer { try? handle.close() }

        var hasher = SHA256()
        if let chunk = try? handle.read(upToCount: fastHashChunkBytes), !chunk.isEmpty {
            hasher.update(data: chunk)
        }
        var sizeLE = fileSize.littleEndian
        withUnsafeBytes(of: &sizeLE) { bytes in
            hasher.update(data: Data(bytes))
        }
        let digest = hasher.finalize()
        return digest.prefix(8).map { String(format: "%02x", $0) }.joined()
    }

    // MARK: - PE 0xAA64, WIM Embedded XML (<ARCH>12</ARCH> & <LANGUAGES>/<DEFAULT>) & ISO Inspection

    /// Parses a PE/COFF header (`MZ` + `e_lfanew` + `PE\0\0` + `Machine`) and returns `"ARM64"` (`0xAA64`),
    /// `"x64"` (`0x8664`), `"x86"` (`0x014C`), or `nil` if not a valid PE binary.
    public static func detectPEArchitecture(data: Data) -> String? {
        guard data.count >= 0x40, data[0] == 0x4D, data[1] == 0x5A else { return nil }
        let eLfanew = Int(readLE32(data, at: 0x3C))
        guard eLfanew >= 0x40, eLfanew + 6 <= data.count else { return nil }
        guard data[eLfanew] == 0x50,
              data[eLfanew + 1] == 0x45,
              data[eLfanew + 2] == 0x00,
              data[eLfanew + 3] == 0x00 else {
            return nil
        }
        let machine = UInt16(data[eLfanew + 4]) | (UInt16(data[eLfanew + 5]) << 8)
        switch machine {
        case 0xAA64: return "ARM64"
        case 0x8664: return "x64"
        case 0x014C: return "x86"
        default: return nil
        }
    }

    public static func detectPEArchitecture(at url: URL) -> String? {
        guard let handle = try? FileHandle(forReadingFrom: url) else { return nil }
        defer { try? handle.close() }
        guard let header = try? handle.read(upToCount: 4096) else { return nil }
        return detectPEArchitecture(data: header)
    }

    /// Reads the embedded UTF-16LE XML metadata block directly from a WIM (`MSWIM\0\0\0`) or ESD (`WLPWM\0\0\0`)
    /// header (offset `0x48` `reshdr_xml`), extracting `<ARCH>12</ARCH>` (ARM64) and `<LANGUAGES>/<DEFAULT>`
    /// with ZERO external tool dependencies.
    public static func parseWimEmbeddedXML(fromFileAt url: URL, baseOffset: UInt64 = 0) -> [WimEdition] {
        guard let handle = try? FileHandle(forReadingFrom: url) else { return [] }
        defer { try? handle.close() }
        do {
            try handle.seek(toOffset: baseOffset)
            guard let hdr = try handle.read(upToCount: 208), hdr.count >= 96 else { return [] }
            let wimMagic = Data([0x4D, 0x53, 0x57, 0x49, 0x4D, 0x00, 0x00, 0x00])
            let esdMagic = Data([0x57, 0x4C, 0x50, 0x57, 0x4D, 0x00, 0x00, 0x00])
            guard hdr.prefix(8) == wimMagic || hdr.prefix(8) == esdMagic else { return [] }

            // WIM_HEADER.rhXmlData sits at offset 72 (0x48), 24-byte WIM_RESHDR_DISK_SHORT:
            //   [0..6]  56-bit LE packed size
            //   [7]     flags
            //   [8..15] UInt64 LE offset relative to WIM start
            //   [16..23] UInt64 LE originalSize
            var packedSize: UInt64 = 0
            for i in 0..<7 {
                packedSize |= UInt64(hdr[72 + i]) << (UInt64(i) * 8)
            }
            let xmlRelOffset = readLE64(hdr, at: 80)
            let xmlOrigSize = readLE64(hdr, at: 88)
            let readSize = xmlOrigSize > 0 ? xmlOrigSize : packedSize
            guard xmlRelOffset >= 96, readSize >= 16, readSize <= 4 * 1024 * 1024 else { return [] }

            try handle.seek(toOffset: baseOffset + xmlRelOffset)
            guard let xmlBytes = try handle.read(upToCount: Int(readSize)), xmlBytes.count >= 16 else {
                return []
            }
            let xmlText: String
            if xmlBytes.count >= 2 && xmlBytes[0] == 0xFF && xmlBytes[1] == 0xFE {
                xmlText = String(data: xmlBytes.dropFirst(2), encoding: .utf16LittleEndian) ?? ""
            } else if let u16 = String(data: xmlBytes, encoding: .utf16LittleEndian), u16.contains("<WIM") {
                xmlText = u16
            } else if let u8 = String(data: xmlBytes, encoding: .utf8), u8.contains("<WIM") {
                xmlText = u8
            } else {
                return []
            }
            return parseWimXMLText(xmlText)
        } catch {
            return []
        }
    }

    public static func parseWimXMLText(_ xmlText: String) -> [WimEdition] {
        guard let doc = try? XMLDocument(xmlString: xmlText, options: []),
              let root = doc.rootElement() else {
            return []
        }
        guard let imageNodes = try? root.nodes(forXPath: "//IMAGE") as? [XMLElement] else {
            return []
        }

        var editions: [WimEdition] = []
        for (fallbackIdx, imgEl) in imageNodes.enumerated() {
            let idx = imgEl.attribute(forName: "INDEX")?.stringValue.flatMap(Int.init) ?? (fallbackIdx + 1)
            let name = firstChildText(in: imgEl, xpath: "NAME")
                ?? firstChildText(in: imgEl, xpath: "DISPLAYNAME")
                ?? "Windows 11"
            let totalBytes = firstChildText(in: imgEl, xpath: "TOTALBYTES").flatMap(UInt64.init) ?? 0
            let archCode = firstChildText(in: imgEl, xpath: "WINDOWS/ARCH")?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            let archStr: String
            switch archCode {
            case "12": archStr = "ARM64"
            case "9":  archStr = "x64"
            case "0":  archStr = "x86"
            case "5":  archStr = "ARM"
            default:   archStr = archCode.isEmpty ? "Unknown" : archCode
            }

            let defaultLang = firstChildText(in: imgEl, xpath: "WINDOWS/LANGUAGES/DEFAULT")?
                .trimmingCharacters(in: .whitespacesAndNewlines)
            let langNodes = (try? imgEl.nodes(forXPath: "WINDOWS/LANGUAGES/LANGUAGE")) ?? []
            var langs = langNodes.compactMap { $0.stringValue?.trimmingCharacters(in: .whitespacesAndNewlines) }
                .filter { !$0.isEmpty }
            if let def = defaultLang, !def.isEmpty, !langs.contains(where: { $0.caseInsensitiveCompare(def) == .orderedSame }) {
                langs.insert(def, at: 0)
            }

            editions.append(WimEdition(
                index: idx,
                name: name,
                architecture: archStr,
                sizeBytes: totalBytes,
                defaultLanguage: (defaultLang?.isEmpty == false) ? defaultLang : langs.first,
                languages: langs
            ))
        }
        return editions
    }

    public struct ISOBinaryMetadata: Equatable, Sendable {
        public let architecture: String?
        public let defaultLanguage: String?
        public let languages: [String]
        public let editions: [WimEdition]
    }

    /// Inspects an ISO-9660 (or hybrid) image for `EFI/BOOT/BOOTAA64.EFI` PE machine (`0xAA64`) and
    /// `SOURCES/INSTALL.{WIM,ESD}` embedded WIM XML (`<ARCH>12</ARCH>`, `<LANGUAGES>/<DEFAULT>`).
    public static func inspectISOBinaryMetadata(at url: URL) -> ISOBinaryMetadata {
        guard let handle = try? FileHandle(forReadingFrom: url) else {
            return ISOBinaryMetadata(architecture: nil, defaultLanguage: nil, languages: [], editions: [])
        }
        defer { try? handle.close() }

        // Read Primary Volume Descriptor at sector 16 (0x8000, 2048 bytes)
        do {
            try handle.seek(toOffset: 0x8000)
            guard let pvd = try handle.read(upToCount: 2048),
                  pvd.count >= 190,
                  pvd[0] == 1,
                  String(data: pvd[1..<6], encoding: .ascii) == "CD001" else {
                return ISOBinaryMetadata(architecture: nil, defaultLanguage: nil, languages: [], editions: [])
            }

            // Root directory record begins at PVD offset 156 (34 bytes)
            let rootExtent = UInt64(readLE32(pvd, at: 156 + 2))
            let rootLength = UInt64(readLE32(pvd, at: 156 + 10))
            guard rootExtent > 0, rootLength > 0, rootLength <= 4 * 1024 * 1024 else {
                return ISOBinaryMetadata(architecture: nil, defaultLanguage: nil, languages: [], editions: [])
            }

            var detectedArch: String? = nil
            var editions: [WimEdition] = []

            if let efiEntry = findISO9660Entry(handle: handle, dirExtent: rootExtent, dirLength: rootLength, targetName: "EFI"),
               let bootDir = findISO9660Entry(handle: handle, dirExtent: efiEntry.extent, dirLength: efiEntry.length, targetName: "BOOT") {
                if let aa64 = findISO9660Entry(handle: handle, dirExtent: bootDir.extent, dirLength: bootDir.length, targetName: "BOOTAA64.EFI") {
                    try handle.seek(toOffset: aa64.extent * 2048)
                    if let peHdr = try handle.read(upToCount: Int(min(aa64.length, 4096))) {
                        detectedArch = detectPEArchitecture(data: peHdr)
                    }
                } else if let x64 = findISO9660Entry(handle: handle, dirExtent: bootDir.extent, dirLength: bootDir.length, targetName: "BOOTX64.EFI") {
                    try handle.seek(toOffset: x64.extent * 2048)
                    if let peHdr = try handle.read(upToCount: Int(min(x64.length, 4096))) {
                        detectedArch = detectPEArchitecture(data: peHdr)
                    }
                }
            }

            if let srcDir = findISO9660Entry(handle: handle, dirExtent: rootExtent, dirLength: rootLength, targetName: "SOURCES") {
                let wimEntry = findISO9660Entry(handle: handle, dirExtent: srcDir.extent, dirLength: srcDir.length, targetName: "INSTALL.WIM")
                    ?? findISO9660Entry(handle: handle, dirExtent: srcDir.extent, dirLength: srcDir.length, targetName: "INSTALL.ESD")
                if let wim = wimEntry {
                    editions = parseWimEmbeddedXML(fromFileAt: url, baseOffset: wim.extent * 2048)
                    if detectedArch == nil, let firstArch = editions.first?.architecture, firstArch != "Unknown" {
                        detectedArch = firstArch
                    }
                }
            }

            let defLang = editions.first?.defaultLanguage ?? editions.compactMap(\.defaultLanguage).first
            let allLangs = Array(Set(editions.flatMap(\.languages))).sorted()
            return ISOBinaryMetadata(
                architecture: detectedArch,
                defaultLanguage: defLang,
                languages: allLangs,
                editions: editions
            )
        } catch {
            return ISOBinaryMetadata(architecture: nil, defaultLanguage: nil, languages: [], editions: [])
        }
    }

    private static func findISO9660Entry(
        handle: FileHandle,
        dirExtent: UInt64,
        dirLength: UInt64,
        targetName: String
    ) -> (extent: UInt64, length: UInt64)? {
        let clampedLen = Int(min(dirLength, 1024 * 1024))
        do {
            try handle.seek(toOffset: dirExtent * 2048)
            guard let dirData = try handle.read(upToCount: clampedLen) else { return nil }
            let targetUpper = targetName.uppercased()
            var pos = 0
            while pos < dirData.count {
                let recLen = Int(dirData[pos])
                if recLen == 0 {
                    // Advance to next 2048-byte sector boundary
                    let nextSector = ((pos / 2048) + 1) * 2048
                    if nextSector <= pos || nextSector >= dirData.count { break }
                    pos = nextSector
                    continue
                }
                guard pos + recLen <= dirData.count, recLen >= 34 else { break }
                let nameLen = Int(dirData[pos + 32])
                if nameLen > 0 && pos + 33 + nameLen <= pos + recLen {
                    let rawName = String(data: dirData[(pos + 33)..<(pos + 33 + nameLen)], encoding: .isoLatin1) ?? ""
                    let cleanName = rawName.split(separator: ";").first.map(String.init) ?? rawName
                    if cleanName.uppercased() == targetUpper {
                        let extent = UInt64(readLE32(dirData, at: pos + 2))
                        let length = UInt64(readLE32(dirData, at: pos + 10))
                        return (extent, length)
                    }
                }
                pos += recLen
            }
        } catch {
            return nil
        }
        return nil
    }

    private static func readLE32(_ data: Data, at offset: Int) -> UInt32 {
        UInt32(data[offset]) |
            (UInt32(data[offset + 1]) << 8) |
            (UInt32(data[offset + 2]) << 16) |
            (UInt32(data[offset + 3]) << 24)
    }

    private static func readLE64(_ data: Data, at offset: Int) -> UInt64 {
        var val: UInt64 = 0
        for i in 0..<8 {
            val |= UInt64(data[offset + i]) << (UInt64(i) * 8)
        }
        return val
    }

    private static func firstChildText(in element: XMLElement, xpath: String) -> String? {
        guard let nodes = try? element.nodes(forXPath: xpath), let first = nodes.first else {
            return nil
        }
        let text = first.stringValue?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        return text.isEmpty ? nil : text
    }

    public static func parseWimEditions(wimPath: String, wimlibPath: String) -> [WimEdition] {
        let output = HardwareInspector.runReadOnlyCommand(
            wimlibPath,
            arguments: ["info", wimPath],
            timeoutSeconds: 6.0
        )
        guard output.exitCode == 0 else { return [] }
        return parseWimInfoText(output.stdout)
    }

    public static func parseWimInfoText(_ text: String) -> [WimEdition] {
        var editions: [WimEdition] = []
        var currentIndex: Int? = nil
        var currentName = "Windows 11"
        var currentArch = "Unknown"
        var currentBytes: UInt64 = 0
        var currentDefaultLang: String? = nil
        var currentLanguages: [String] = []

        func flush() {
            if let idx = currentIndex {
                editions.append(WimEdition(
                    index: idx,
                    name: currentName,
                    architecture: currentArch,
                    sizeBytes: currentBytes,
                    defaultLanguage: currentDefaultLang ?? currentLanguages.first,
                    languages: currentLanguages
                ))
            }
        }

        for rawLine in text.split(separator: "\n", omittingEmptySubsequences: false) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.hasPrefix("Index:") {
                flush()
                let val = line.dropFirst("Index:".count).trimmingCharacters(in: .whitespaces)
                currentIndex = Int(val)
                currentName = "Windows 11"
                currentArch = "Unknown"
                currentBytes = 0
                currentDefaultLang = nil
                currentLanguages = []
            } else if line.hasPrefix("Name:") {
                currentName = line.dropFirst("Name:".count).trimmingCharacters(in: .whitespaces)
            } else if line.hasPrefix("Architecture:") {
                currentArch = line.dropFirst("Architecture:".count).trimmingCharacters(in: .whitespaces)
            } else if line.hasPrefix("Total Bytes:") {
                let val = line.dropFirst("Total Bytes:".count).trimmingCharacters(in: .whitespaces)
                currentBytes = UInt64(val) ?? 0
            } else if line.hasPrefix("Default Language:") {
                let val = line.dropFirst("Default Language:".count).trimmingCharacters(in: .whitespaces)
                if !val.isEmpty {
                    currentDefaultLang = val
                    if !currentLanguages.contains(val) {
                        currentLanguages.append(val)
                    }
                }
            } else if line.hasPrefix("Languages:") {
                let val = line.dropFirst("Languages:".count).trimmingCharacters(in: .whitespaces)
                for tok in val.split(whereSeparator: { $0 == " " || $0 == "," }) {
                    let s = String(tok).trimmingCharacters(in: .whitespaces)
                    if !s.isEmpty && !currentLanguages.contains(s) {
                        currentLanguages.append(s)
                    }
                }
            }
        }
        flush()
        return editions
    }

    // MARK: - Standalone Bundle Roots & Auto Discovery (Images & AsiWin Assets)

    public static let standaloneBundleFolderNames: [String] = [
        "AsiWin-Installer",
        "AsiWin-M4-Installer",
        "AsiWin-M2-Installer"
    ]

    /// Returns candidate standalone bundle directories in strict priority order:
    /// 1. Parent directory right next to `AsiWin Installer.app` (`Bundle.main.bundleURL.deletingLastPathComponent()`).
    /// 2. Any mounted `/Volumes/*/{AsiWin-Installer,AsiWin-M4-Installer,AsiWin-M2-Installer}/` folders (sorted deterministically).
    public static func standaloneBundleRoots(
        bundleURL: URL = Bundle.main.bundleURL,
        volumesRoot: URL = URL(fileURLWithPath: "/Volumes", isDirectory: true)
    ) -> [String] {
        let fm = FileManager.default
        var roots: [String] = []
        var seen: Set<String> = []

        func appendIfDirectory(_ url: URL) {
            let path = url.standardizedFileURL.path
            guard !path.isEmpty, !seen.contains(path) else { return }
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: path, isDirectory: &isDir), isDir.boolValue else { return }
            seen.insert(path)
            roots.append(path)
        }

        // Priority 1: folder right next to AsiWin Installer.app (e.g. /Volumes/Samsung SSD/AsiWin-M2-Installer)
        let bundleSiblingDir = bundleURL.standardizedFileURL.deletingLastPathComponent()
        appendIfDirectory(bundleSiblingDir)

        // Priority 2: scan /Volumes/*/AsiWin-M2-Installer/ across all mounted external drives
        var volIsDir: ObjCBool = false
        if fm.fileExists(atPath: volumesRoot.path, isDirectory: &volIsDir), volIsDir.boolValue,
           let volumes = try? fm.contentsOfDirectory(atPath: volumesRoot.path).sorted() {
            for volName in volumes {
                if volName.hasPrefix(".") { continue }
                let volURL = volumesRoot.appendingPathComponent(volName, isDirectory: true)
                for folderName in standaloneBundleFolderNames {
                    appendIfDirectory(volURL.appendingPathComponent(folderName, isDirectory: true))
                }
            }
        }

        return roots
    }

    public static func discoverImages(
        repoRoot: String? = nil,
        wimlibPath: String? = nil,
        additionalSearchDirs: [String] = [],
        bundleURL: URL = Bundle.main.bundleURL,
        volumesRoot: URL = URL(fileURLWithPath: "/Volumes", isDirectory: true),
        includeSystemFallbacks: Bool = true,
        minFileSizeBytes: UInt64 = 50 * 1024 * 1024
    ) -> [WindowsImageInfo] {
        let fm = FileManager.default
        let home = fm.homeDirectoryForCurrentUser.path

        var orderedDirs: [String] = []
        var seenDirs: Set<String> = []
        func appendDir(_ raw: String) {
            let canonical = URL(fileURLWithPath: raw).standardizedFileURL.path
            guard !canonical.isEmpty, !seenDirs.contains(canonical) else { return }
            seenDirs.insert(canonical)
            orderedDirs.append(canonical)
        }

        // 1. Caller-provided explicit search directories
        for dir in additionalSearchDirs {
            appendDir(dir)
        }

        // 2. Standalone app bundle sibling folder & mounted /Volumes/*/AsiWin-M2-Installer/ (TOP priority!)
        for root in standaloneBundleRoots(bundleURL: bundleURL, volumesRoot: volumesRoot) {
            appendDir("\(root)/images")
            appendDir(root)
            appendDir("\(root)/boot")
        }

        // 3. Fallback dev volume, repo root, and user folders
        if includeSystemFallbacks {
            appendDir("/Volumes/w11-dev/images")
        }
        if let root = repoRoot {
            appendDir(URL(fileURLWithPath: root).appendingPathComponent("images").path)
            appendDir(root)
        }
        if includeSystemFallbacks {
            appendDir("\(home)/Downloads")
            appendDir("\(home)/Desktop")
        }

        let allowedExts: Set<String> = ["iso", "wim", "esd", "qcow2", "img"]
        // Never offer protected golden base images or helper unattend ISOs; DO auto-detect winram-l4-signed.img!
        let excludedNames: Set<String> = ["autounattend.iso", "winram.img"]

        struct RankedImage {
            let info: WindowsImageInfo
            let sourceRank: Int
        }

        var seenPaths: Set<String> = []
        var discovered: [RankedImage] = []

        for (dirRank, dir) in orderedDirs.enumerated() {
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: dir, isDirectory: &isDir), isDir.boolValue else { continue }
            guard let items = try? fm.contentsOfDirectory(atPath: dir) else { continue }
            for name in items {
                if name.hasPrefix("._") || name.hasPrefix(".") { continue }
                let lower = name.lowercased()
                if excludedNames.contains(lower) { continue }
                let ext = URL(fileURLWithPath: name).pathExtension.lowercased()
                guard allowedExts.contains(ext) else { continue }

                let fullURL = URL(fileURLWithPath: dir).appendingPathComponent(name)
                let canonical = fullURL.standardizedFileURL.path
                guard !seenPaths.contains(canonical) else { continue }
                seenPaths.insert(canonical)

                let fileSize = (try? fm.attributesOfItem(atPath: canonical)[.size] as? NSNumber)?.uint64Value ?? 0
                guard fileSize >= minFileSizeBytes else { continue }

                let info = inspectImage(at: fullURL, wimlibPath: wimlibPath)
                if info.kind != .unknown {
                    discovered.append(RankedImage(info: info, sourceRank: dirRank))
                }
            }
        }

        return discovered.sorted { lhs, rhs in
            if lhs.info.isRecommended != rhs.info.isRecommended {
                return lhs.info.isRecommended && !rhs.info.isRecommended
            }
            if lhs.info.isARM64Verified != rhs.info.isARM64Verified {
                return lhs.info.isARM64Verified && !rhs.info.isARM64Verified
            }
            let lPriority = discoveryPriority(lhs.info)
            let rPriority = discoveryPriority(rhs.info)
            if lPriority != rPriority { return lPriority > rPriority }
            if lhs.sourceRank != rhs.sourceRank { return lhs.sourceRank < rhs.sourceRank }
            return lhs.info.fileName.localizedCaseInsensitiveCompare(rhs.info.fileName) == .orderedAscending
        }.map(\.info)
    }

    private static func discoveryPriority(_ image: WindowsImageInfo) -> Int {
        let lower = image.fileName.lowercased()
        if lower == "win11-arm64-l4-installed.qcow2" { return 100 }
        if image.kind == .iso && lower.contains("windows11") && lower.contains("arm64") { return 90 }
        if lower == "winram-l4-signed.img" { return 80 }
        if image.kind == .qcow2 { return 70 }
        if image.kind == .iso { return 60 }
        if image.kind == .rawImg { return 50 }
        return 10
    }

    public static func discoverAssets(
        hardware: HardwareSnapshot?,
        customRepoRoot: String? = nil,
        bundleURL: URL = Bundle.main.bundleURL,
        volumesRoot: URL = URL(fileURLWithPath: "/Volumes", isDirectory: true),
        includeSystemFallbacks: Bool = true
    ) -> AssetInventory {
        let fm = FileManager.default
        let standaloneRoots = standaloneBundleRoots(bundleURL: bundleURL, volumesRoot: volumesRoot)
        let repoRoot = resolveRepoRoot(
            customRepoRoot: customRepoRoot,
            includeSystemFallbacks: includeSystemFallbacks
        )
        let bundleRes: String? = {
            let fromURL = bundleURL.appendingPathComponent("Contents/Resources", isDirectory: true).standardizedFileURL.path
            var isDir: ObjCBool = false
            if fm.fileExists(atPath: fromURL, isDirectory: &isDir), isDir.boolValue {
                return fromURL
            }
            return includeSystemFallbacks ? Bundle.main.resourcePath : nil
        }()

        func deduplicated(_ paths: [String]) -> [String] {
            var seen: Set<String> = []
            var out: [String] = []
            for p in paths {
                let norm = URL(fileURLWithPath: p).standardizedFileURL.path
                if !norm.isEmpty && !seen.contains(norm) {
                    seen.insert(norm)
                    out.append(norm)
                }
            }
            return out
        }

        // 1. ASIBOOT0 Bootloader discovery (sibling & /Volumes/*/{AsiWin-Installer,AsiWin-M4-Installer,AsiWin-M2-Installer}/ FIRST!)
        let socIdLower = hardware?.socProfile.socId.lowercased() ?? "t8112"
        let isM4Family = ["t8132", "t6040", "t6041"].contains(socIdLower)
        let preferredBootName = hardware?.socProfile.bootBinName ?? StubOSManager.bootBinName(forSocId: socIdLower)
        let allSupportedBootNames = StubOSManager.supportedSoCIds.map { StubOSManager.bootBinName(forSocId: $0) }
        let fallbackBootNames = allSupportedBootNames.filter { $0 != preferredBootName }

        var bootCandidates: [String] = []
        // Preferred SoC boot.bin in standalone bundle roots
        for root in standaloneRoots {
            bootCandidates.append("\(root)/images/\(preferredBootName)")
            bootCandidates.append("\(root)/boot/\(preferredBootName)")
            bootCandidates.append("\(root)/\(preferredBootName)")
        }
        // Preferred SoC boot.bin in custom repo / app resources / dev volume
        if let custom = customRepoRoot, !custom.isEmpty {
            bootCandidates.append("\(custom)/images/\(preferredBootName)")
            bootCandidates.append("\(custom)/installer/Resources/\(preferredBootName)")
        }
        if let res = bundleRes {
            bootCandidates.append("\(res)/\(preferredBootName)")
            bootCandidates.append("\(res)/boot/\(preferredBootName)")
        }
        if includeSystemFallbacks {
            if isM4Family {
                bootCandidates.append("/Volumes/w11-dev/m4-stage/images/\(preferredBootName)")
            }
            bootCandidates.append("/Volumes/w11-dev/images/\(preferredBootName)")
            if let root = repoRoot {
                bootCandidates.append("\(root)/images/\(preferredBootName)")
                bootCandidates.append("\(root)/installer/Resources/\(preferredBootName)")
            }
        }
        // Verified fallback boot.bin names (t8112 / t8132 / t6040 / t6041) — standalone roots FIRST, then dev fallbacks
        for fbName in fallbackBootNames {
            for root in standaloneRoots {
                bootCandidates.append("\(root)/images/\(fbName)")
                bootCandidates.append("\(root)/boot/\(fbName)")
                bootCandidates.append("\(root)/\(fbName)")
            }
            if let res = bundleRes {
                bootCandidates.append("\(res)/\(fbName)")
                bootCandidates.append("\(res)/boot/\(fbName)")
            }
            if includeSystemFallbacks {
                bootCandidates.append("/Volumes/w11-dev/m4-stage/images/\(fbName)")
                bootCandidates.append("/Volumes/w11-dev/images/\(fbName)")
                if let root = repoRoot {
                    bootCandidates.append("\(root)/images/\(fbName)")
                }
            }
        }

        var bootBinPath: String? = nil
        var bootValidation = BootBinValidation(
            isValid: false,
            magicOffset: nil,
            headerSize: nil,
            embeddedSoC: nil,
            sha256Prefix: nil,
            summary: "Файл \(preferredBootName) не найден"
        )
        var firstExistingInvalidBoot: (path: String, validation: BootBinValidation)? = nil

        for candidate in deduplicated(bootCandidates) where fm.fileExists(atPath: candidate) {
            let validation = validateBootBin(at: URL(fileURLWithPath: candidate))
            if validation.isValid {
                bootBinPath = candidate
                bootValidation = validation
                break
            } else if firstExistingInvalidBoot == nil {
                firstExistingInvalidBoot = (candidate, validation)
            }
        }
        if bootBinPath == nil, let invalid = firstExistingInvalidBoot {
            bootBinPath = invalid.path
            bootValidation = invalid.validation
        }

        // 2. Signed WDK ARM64 drivers directory (`wdk-signed/` + `AsiWinTestCert.cer` + `wdk_build_manifest.json`)
        var driverDirCandidates: [String] = []
        for root in standaloneRoots {
            driverDirCandidates.append("\(root)/wdk-signed")
            driverDirCandidates.append("\(root)/drivers/wdk-signed")
            driverDirCandidates.append("\(root)/drivers")
        }
        if let custom = customRepoRoot, !custom.isEmpty {
            driverDirCandidates.append("\(custom)/wdk-signed")
            driverDirCandidates.append("\(custom)/drivers/wdk-signed")
            driverDirCandidates.append("\(custom)/installer/Resources/wdk-signed")
        }
        if let res = bundleRes {
            driverDirCandidates.append("\(res)/wdk-signed")
        }
        if includeSystemFallbacks {
            if isM4Family {
                driverDirCandidates.append("/Volumes/w11-dev/m4-stage/wdk-signed")
            }
            driverDirCandidates.append("/Volumes/w11-dev/drivers-build/wdk-signed")
            if let root = repoRoot {
                driverDirCandidates.append("\(root)/drivers/wdk-signed")
                driverDirCandidates.append("\(root)/installer/Resources/wdk-signed")
            }
        }

        var signedDriversDir: String? = nil
        var signedDriverCount = 0
        var signedDriverNames: [String] = []
        var signedInfCount = 0
        var appleBtInfPresent = false
        var appleBtBundlePresent = false
        var strayAppleBtInfInWlanBt = false
        var strayAppleBtInfPath: String? = nil
        var appleMediaMftPresent = false
        var appleAneBundlePresent = false
        var appleAgxWddmDir: String? = nil
        var appleAgxWddmPresent = false
        var borealisUmdDir: String? = nil
        var borealisUmdFiles: [String] = []
        var borealisVulkanIcdPresent = false
        var vulkanIcdPresent = false
        var testCertPath: String? = nil
        var driverManifestPath: String? = nil
        var fallbackEmptyDriversDir: String? = nil

        for dir in deduplicated(driverDirCandidates) {
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: dir, isDirectory: &isDir), isDir.boolValue else { continue }
            let inspection = inspectSignedDriversDir(dir)
            if inspection.count > 0 {
                signedDriversDir = dir
                signedDriverCount = inspection.count
                signedDriverNames = inspection.driverNames
                signedInfCount = inspection.infCount
                appleBtInfPresent = inspection.appleBtInfPresent
                appleBtBundlePresent = inspection.appleBtBundlePresent
                strayAppleBtInfInWlanBt = inspection.strayAppleBtInfInWlanBt
                strayAppleBtInfPath = inspection.strayAppleBtInfPath
                appleMediaMftPresent = inspection.appleMediaMftPresent
                appleAneBundlePresent = inspection.appleAneBundlePresent
                appleAgxWddmDir = inspection.appleAgxWddmDir
                appleAgxWddmPresent = inspection.appleAgxWddmPresent
                vulkanIcdPresent = inspection.vulkanIcdPresent
                testCertPath = inspection.testCertPath
                driverManifestPath = inspection.manifestPath
                break
            } else if fallbackEmptyDriversDir == nil {
                fallbackEmptyDriversDir = dir
            }
        }
        if signedDriversDir == nil, let fallbackDir = fallbackEmptyDriversDir {
            signedDriversDir = fallbackDir
        }

        // 2b. Optional Borealis WDDM 3D driver (`AppleAgxWddm`) discovery
        if !appleAgxWddmPresent {
            var wddmCandidates: [String] = []
            for root in standaloneRoots {
                wddmCandidates.append("\(root)/AppleAgxWddm")
                wddmCandidates.append("\(root)/wdk-signed/AppleAgxWddm")
                wddmCandidates.append("\(root)/borealis/AppleAgxWddm")
            }
            if let custom = customRepoRoot, !custom.isEmpty {
                wddmCandidates.append("\(custom)/AppleAgxWddm")
                wddmCandidates.append("\(custom)/wdk-signed/AppleAgxWddm")
            }
            if let res = bundleRes {
                wddmCandidates.append("\(res)/AppleAgxWddm")
                wddmCandidates.append("\(res)/wdk-signed/AppleAgxWddm")
            }
            if includeSystemFallbacks {
                if isM4Family {
                    wddmCandidates.append("/Volumes/w11-dev/borealis-build/Glass-m4/build/apple-agx-wddm")
                    wddmCandidates.append("/Volumes/w11-dev/m4-stage/AppleAgxWddm")
                }
                wddmCandidates.append("/Volumes/w11-dev/borealis-build/Glass/build/apple-agx-wddm")
                wddmCandidates.append("/Volumes/w11-dev/drivers-build/wdk-signed/AppleAgxWddm")
            }
            for cand in deduplicated(wddmCandidates) where isValidAppleAgxWddmDir(cand) {
                appleAgxWddmDir = cand
                appleAgxWddmPresent = true
                break
            }
        }

        // 2c. Optional Borealis UMD bundle (`AuroraD3D11Triton.dll`, `AuroraD3D12*.dll`, `vulkan_asahi.dll`, `dxvk_*.dll`, `asahi_d3dkmt_icd.json`)
        var umdCandidates: [String] = []
        for root in standaloneRoots {
            umdCandidates.append("\(root)/borealis-umd")
            umdCandidates.append("\(root)/BorealisUMD")
            umdCandidates.append("\(root)/wdk-signed/BorealisUMD")
            umdCandidates.append("\(root)/borealis")
        }
        if let custom = customRepoRoot, !custom.isEmpty {
            umdCandidates.append("\(custom)/borealis-umd")
            umdCandidates.append("\(custom)/BorealisUMD")
        }
        if let res = bundleRes {
            umdCandidates.append("\(res)/borealis-umd")
            umdCandidates.append("\(res)/BorealisUMD")
            umdCandidates.append("\(res)/wdk-signed/BorealisUMD")
        }
        if let drvDir = signedDriversDir {
            umdCandidates.append("\(drvDir)/BorealisUMD")
            umdCandidates.append("\(drvDir)/borealis-umd")
        }
        if includeSystemFallbacks {
            umdCandidates.append("/Volumes/w11-dev/borealis-build/out/borealis-umd-bundle-\(socIdLower)")
            if isM4Family {
                umdCandidates.append("/Volumes/w11-dev/borealis-build/out/borealis-umd-bundle-m4")
            }
            umdCandidates.append("/Volumes/w11-dev/borealis-build/out/borealis-umd-bundle-t8112")
        }
        for cand in deduplicated(umdCandidates) {
            let found = inspectBorealisUmdDir(cand)
            if !found.files.isEmpty {
                borealisUmdDir = cand
                borealisUmdFiles = found.files
                borealisVulkanIcdPresent = found.hasVulkanIcd
                break
            }
        }

        // 3. Firmware pack (`firmware-pack/` with `brcm/`, `AppleFirmware/isp/`, `j413-vendorfw/tpmtfw-j413.bin`)
        var firmwareDirCandidates: [String] = []
        for root in standaloneRoots {
            firmwareDirCandidates.append("\(root)/firmware-pack")
            firmwareDirCandidates.append("\(root)/images/firmware-pack")
        }
        if let custom = customRepoRoot, !custom.isEmpty {
            firmwareDirCandidates.append("\(custom)/firmware-pack")
            firmwareDirCandidates.append("\(custom)/images/firmware-pack")
        }
        if let res = bundleRes {
            firmwareDirCandidates.append("\(res)/firmware-pack")
        }
        if includeSystemFallbacks {
            firmwareDirCandidates.append("/Volumes/w11-dev/images/firmware-pack")
            firmwareDirCandidates.append("/Volumes/w11-dev/l4-stage/firmware-pack")
            if let root = repoRoot {
                firmwareDirCandidates.append("\(root)/firmware-pack")
                firmwareDirCandidates.append("\(root)/images/firmware-pack")
            }
        }

        var firmwarePackDir: String? = nil
        var firmwarePackValid = false
        var firmwarePackSummary = "Пакет firmware-pack не найден"

        for dir in deduplicated(firmwareDirCandidates) {
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: dir, isDirectory: &isDir), isDir.boolValue else { continue }
            let fwCheck = validateFirmwarePack(in: dir)
            if fwCheck.isValid {
                firmwarePackDir = dir
                firmwarePackValid = true
                firmwarePackSummary = fwCheck.summary
                break
            } else if firmwarePackDir == nil {
                firmwarePackDir = dir
                firmwarePackSummary = fwCheck.summary
            }
        }

        // 4. Boot Guard (`harden_windows_update.ps1`), Firmware Collector, ASIBOOT0 Packer (`pack_boot_bin.py`) & `asiwin_diag.exe`
        var bootGuardCandidates: [String] = []
        var fwCollectorCandidates: [String] = []
        var packBootCandidates: [String] = []
        var diagExeCandidates: [String] = []

        for root in standaloneRoots {
            bootGuardCandidates.append("\(root)/tools/harden_windows_update.ps1")
            bootGuardCandidates.append("\(root)/tools/wdk_build/harden_windows_update.ps1")
            bootGuardCandidates.append("\(root)/harden_windows_update.ps1")

            fwCollectorCandidates.append("\(root)/tools/m2_extract_and_stage.py")
            fwCollectorCandidates.append("\(root)/bringup/m2_extract_and_stage.py")
            fwCollectorCandidates.append("\(root)/m2_extract_and_stage.py")

            packBootCandidates.append("\(root)/tools/pack_boot_bin.py")
            packBootCandidates.append("\(root)/hypervisor/pack_boot_bin.py")
            packBootCandidates.append("\(root)/pack_boot_bin.py")

            diagExeCandidates.append("\(root)/tools/asiwin_diag.exe")
            diagExeCandidates.append("\(root)/asiwin_diag.exe")
        }
        if let res = bundleRes {
            bootGuardCandidates.append("\(res)/helpers/harden_windows_update.ps1")
            bootGuardCandidates.append("\(res)/harden_windows_update.ps1")

            fwCollectorCandidates.append("\(res)/helpers/m2_extract_and_stage.py")
            fwCollectorCandidates.append("\(res)/m2_extract_and_stage.py")

            packBootCandidates.append("\(res)/helpers/pack_boot_bin.py")
            packBootCandidates.append("\(res)/pack_boot_bin.py")
        }
        if let root = repoRoot {
            bootGuardCandidates.append("\(root)/tools/wdk_build/harden_windows_update.ps1")
            fwCollectorCandidates.append("\(root)/bringup/m2_extract_and_stage.py")
            packBootCandidates.append("\(root)/hypervisor/pack_boot_bin.py")
            diagExeCandidates.append("\(root)/tools/winpe_diag/asiwin_diag.exe")
            diagExeCandidates.append("\(root)/tools/asiwin_diag.exe")
        }
        if let drvDir = signedDriversDir {
            diagExeCandidates.append("\(drvDir)/asiwin_diag.exe")
        }

        let bootGuardPath = deduplicated(bootGuardCandidates).first { fm.fileExists(atPath: $0) }
        let firmwareCollectorPath = deduplicated(fwCollectorCandidates).first { fm.fileExists(atPath: $0) }
        let packBootScriptPath = deduplicated(packBootCandidates).first { fm.fileExists(atPath: $0) }
        let asiwinDiagPath = deduplicated(diagExeCandidates).first { fm.fileExists(atPath: $0) }

        // Determine which standalone bundle root actually supplied assets (if any)
        let matchedStandaloneRoot = standaloneRoots.first { root in
            let prefix = root.hasSuffix("/") ? root : "\(root)/"
            return [bootBinPath, signedDriversDir, appleAgxWddmDir, borealisUmdDir, firmwarePackDir, bootGuardPath, asiwinDiagPath]
                .compactMap { $0 }
                .contains { $0 == root || $0.hasPrefix(prefix) }
        }

        return AssetInventory(
            repoRoot: repoRoot,
            standaloneBundleRoot: matchedStandaloneRoot,
            bootBinPath: bootBinPath,
            bootBinValid: bootValidation.isValid,
            bootBinSummary: bootValidation.summary,
            signedDriversDir: signedDriversDir,
            signedDriverCount: signedDriverCount,
            signedDriverNames: signedDriverNames,
            signedInfCount: signedInfCount,
            appleBtInfPresent: appleBtInfPresent,
            appleBtBundlePresent: appleBtBundlePresent,
            strayAppleBtInfInWlanBt: strayAppleBtInfInWlanBt,
            strayAppleBtInfPath: strayAppleBtInfPath,
            appleMediaMftPresent: appleMediaMftPresent,
            appleAneBundlePresent: appleAneBundlePresent,
            appleAgxWddmDir: appleAgxWddmDir,
            appleAgxWddmPresent: appleAgxWddmPresent,
            borealisUmdDir: borealisUmdDir,
            borealisUmdFiles: borealisUmdFiles,
            borealisVulkanIcdPresent: borealisVulkanIcdPresent,
            vulkanIcdPresent: vulkanIcdPresent,
            testCertPath: testCertPath,
            driverManifestPath: driverManifestPath,
            firmwarePackDir: firmwarePackDir,
            firmwarePackValid: firmwarePackValid,
            firmwarePackSummary: firmwarePackSummary,
            bootGuardScriptPath: bootGuardPath,
            firmwareCollectorPath: firmwareCollectorPath,
            packBootScriptPath: packBootScriptPath,
            asiwinDiagPath: asiwinDiagPath
        )
    }

    public static func validateFirmwarePack(in directory: String) -> (isValid: Bool, summary: String) {
        let fm = FileManager.default
        let baseURL = URL(fileURLWithPath: directory, isDirectory: true)

        func nonEmptyDirectory(_ relativePath: String) -> Bool {
            let path = baseURL.appendingPathComponent(relativePath, isDirectory: true).path
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: path, isDirectory: &isDir), isDir.boolValue else { return false }
            guard let items = try? fm.contentsOfDirectory(atPath: path) else { return false }
            return items.contains { !$0.hasPrefix(".") }
        }

        let hasBrcm = nonEmptyDirectory("brcm")
        let hasIsp = nonEmptyDirectory("AppleFirmware/isp")
        let topEntries = (try? fm.contentsOfDirectory(atPath: baseURL.path)) ?? []
        let vendorFwSubdirs = topEntries.filter { !$0.hasPrefix(".") && $0.lowercased().hasSuffix("-vendorfw") }
        let hasVendorFw = vendorFwSubdirs.contains { nonEmptyDirectory($0) } ||
            nonEmptyDirectory("vendorfw")
        let hasManifest = fm.fileExists(atPath: baseURL.appendingPathComponent("firmware_manifest.json").path) ||
            fm.fileExists(atPath: baseURL.appendingPathComponent("vendorfw_manifest.json").path)

        var parts: [String] = []
        if hasBrcm { parts.append("brcm") }
        if hasIsp { parts.append("AppleFirmware/isp") }
        if hasVendorFw { parts.append("vendorfw") }
        if hasManifest { parts.append("manifest") }

        let isValid = hasBrcm || hasIsp || hasVendorFw
        if isValid {
            return (true, "firmware-pack OK (\(parts.joined(separator: ", ")))")
        }
        return (false, "Каталог \(baseURL.lastPathComponent) не содержит прошивок brcm/ISP/vendorfw")
    }

    private static func resolveRepoRoot(
        customRepoRoot: String?,
        includeSystemFallbacks: Bool = true
    ) -> String? {
        let fm = FileManager.default
        var candidates: [String] = []
        if let custom = customRepoRoot, !custom.isEmpty {
            candidates.append(custom)
        }
        if includeSystemFallbacks {
            let cwd = fm.currentDirectoryPath
            candidates.append(cwd)
            candidates.append(URL(fileURLWithPath: cwd).deletingLastPathComponent().path)
            candidates.append("\(fm.homeDirectoryForCurrentUser.path)/Desktop/w11")
        }

        for path in candidates {
            let marker1 = "\(path)/bringup/m2_extract_and_stage.py"
            let marker2 = "\(path)/tools/wdk_build/harden_windows_update.ps1"
            if fm.fileExists(atPath: marker1) || fm.fileExists(atPath: marker2) {
                return path
            }
        }
        return nil
    }

    private struct SignedDriversInspection {
        let count: Int
        let driverNames: [String]
        let infCount: Int
        let appleBtInfPresent: Bool
        let appleBtBundlePresent: Bool
        let strayAppleBtInfInWlanBt: Bool
        let strayAppleBtInfPath: String?
        let appleMediaMftPresent: Bool
        let appleAneBundlePresent: Bool
        let appleAgxWddmDir: String?
        let appleAgxWddmPresent: Bool
        let vulkanIcdPresent: Bool
        let testCertPath: String?
        let manifestPath: String?
    }

    private static func isValidAppleAgxWddmDir(_ directory: String) -> Bool {
        let fm = FileManager.default
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: directory, isDirectory: &isDir), isDir.boolValue,
              let files = try? fm.contentsOfDirectory(atPath: directory) else {
            return false
        }
        let lower = Set(files.filter { !$0.hasPrefix("._") }.map { $0.lowercased() })
        return lower.contains("appleagxwddm.sys") && lower.contains("appleagxwddm.inf")
    }

    private static func inspectBorealisUmdDir(_ directory: String) -> (files: [String], hasVulkanIcd: Bool) {
        let fm = FileManager.default
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: directory, isDirectory: &isDir), isDir.boolValue,
              let items = try? fm.contentsOfDirectory(atPath: directory) else {
            return ([], false)
        }
        let clean = items.filter { !$0.hasPrefix(".") && !$0.hasPrefix("._") }.sorted()
        let matched = clean.filter { name in
            let low = name.lowercased()
            return low == "aurorad3d11triton.dll" ||
                (low.hasPrefix("aurorad3d12") && low.hasSuffix(".dll")) ||
                low == "vulkan_asahi.dll" ||
                (low.hasPrefix("dxvk_") && low.hasSuffix(".dll")) ||
                low == "asahi_d3dkmt_icd.json"
        }
        let lowerMatched = Set(matched.map { $0.lowercased() })
        let hasVkIcd = lowerMatched.contains("vulkan_asahi.dll") && lowerMatched.contains("asahi_d3dkmt_icd.json")
        return (matched, hasVkIcd)
    }

    private static func inspectSignedDriversDir(_ directory: String) -> SignedDriversInspection {
        let fm = FileManager.default
        guard let subitems = try? fm.contentsOfDirectory(atPath: directory) else {
            return SignedDriversInspection(
                count: 0,
                driverNames: [],
                infCount: 0,
                appleBtInfPresent: false,
                appleBtBundlePresent: false,
                strayAppleBtInfInWlanBt: false,
                strayAppleBtInfPath: nil,
                appleMediaMftPresent: false,
                appleAneBundlePresent: false,
                appleAgxWddmDir: nil,
                appleAgxWddmPresent: false,
                vulkanIcdPresent: false,
                testCertPath: nil,
                manifestPath: nil
            )
        }
        var driverNames: [String] = []
        var totalInfs = 0
        var hasAppleBtInf = false
        var hasAppleBtBundle = false
        var hasStrayAppleBtInfInWlanBt = false
        var strayBtPath: String? = nil
        var hasAppleMediaMft = false
        var hasAppleAneBundle = false
        var foundWddmDir: String? = nil
        var hasWddm = false
        var hasVk = false

        for item in subitems.sorted() {
            if item.hasPrefix(".") { continue }
            let subPath = URL(fileURLWithPath: directory).appendingPathComponent(item).path
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: subPath, isDirectory: &isDir), isDir.boolValue else { continue }
            guard let files = try? fm.contentsOfDirectory(atPath: subPath) else { continue }
            let visibleFiles = files.filter { !$0.hasPrefix("._") }
            let lowerFiles = visibleFiles.map { $0.lowercased() }
            if lowerFiles.contains("appleagxvkicd.dll") {
                hasVk = true
            }
            let infFiles = lowerFiles.filter { $0.hasSuffix(".inf") }
            let hasSys = lowerFiles.contains { $0.hasSuffix(".sys") }
            let hasInf = !infFiles.isEmpty
            let hasCat = lowerFiles.contains { $0.hasSuffix(".cat") }
            let lowerItem = item.lowercased()

            if lowerItem == "appleagxwddm" {
                if lowerFiles.contains("appleagxwddm.sys") && lowerFiles.contains("appleagxwddm.inf") {
                    foundWddmDir = subPath
                    hasWddm = true
                }
                continue
            }

            let isValidBundle: Bool
            var validInfContribution = infFiles.count
            if lowerItem == "applebt" {
                // Standalone Bluetooth BTHX bundle requires AppleBt.sys + AppleBt.inf + applebt.cat
                isValidBundle = lowerFiles.contains("applebt.sys") &&
                    lowerFiles.contains("applebt.inf") &&
                    lowerFiles.contains("applebt.cat")
                if isValidBundle {
                    hasAppleBtBundle = true
                    hasAppleBtInf = true
                }
            } else if lowerItem == "applewlanbt" {
                isValidBundle = lowerFiles.contains("applewlanbt.sys") &&
                    lowerFiles.contains("applewlanbt.inf") &&
                    lowerFiles.contains("applewlanbt.cat")
                // Detect stray AppleBt.inf inside AppleWlanBt/ (causes duplicate/broken BT driver staging!)
                if let strayFile = visibleFiles.first(where: { $0.lowercased() == "applebt.inf" }) {
                    hasStrayAppleBtInfInWlanBt = true
                    strayBtPath = URL(fileURLWithPath: subPath).appendingPathComponent(strayFile).path
                    validInfContribution = max(0, validInfContribution - 1)
                }
            } else if lowerItem == "applemedia" {
                isValidBundle = lowerFiles.contains("applemedia.sys") &&
                    lowerFiles.contains("applemedia.inf") &&
                    lowerFiles.contains("applemedia.cat")
                if isValidBundle && lowerFiles.contains("applemediamft.dll") {
                    hasAppleMediaMft = true
                }
            } else if lowerItem == "appleane" {
                isValidBundle = lowerFiles.contains("appleane.sys") &&
                    lowerFiles.contains("appleane.inf") &&
                    lowerFiles.contains("appleane.cat")
                if isValidBundle {
                    hasAppleAneBundle = true
                }
            } else {
                isValidBundle = hasSys && hasInf && hasCat
            }

            if isValidBundle {
                driverNames.append(item)
                totalInfs += validInfContribution
            }
        }

        let certCandidate = URL(fileURLWithPath: directory).appendingPathComponent("AsiWinTestCert.cer").path
        let manifestCandidate = URL(fileURLWithPath: directory).appendingPathComponent("wdk_build_manifest.json").path
        return SignedDriversInspection(
            count: driverNames.count,
            driverNames: driverNames,
            infCount: totalInfs,
            appleBtInfPresent: hasAppleBtInf,
            appleBtBundlePresent: hasAppleBtBundle,
            strayAppleBtInfInWlanBt: hasStrayAppleBtInfInWlanBt,
            strayAppleBtInfPath: strayBtPath,
            appleMediaMftPresent: hasAppleMediaMft,
            appleAneBundlePresent: hasAppleAneBundle,
            appleAgxWddmDir: foundWddmDir,
            appleAgxWddmPresent: hasWddm,
            vulkanIcdPresent: hasVk,
            testCertPath: fm.fileExists(atPath: certCandidate) ? certCandidate : nil,
            manifestPath: fm.fileExists(atPath: manifestCandidate) ? manifestCandidate : nil
        )
    }
}
