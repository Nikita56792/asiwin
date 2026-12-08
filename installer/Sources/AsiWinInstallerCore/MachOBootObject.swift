// SPDX-License-Identifier: MIT
// Copyright (c) 2026 AsiWin Project Contributors
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

import CryptoKit
import Darwin
import Foundation

// MARK: - Errors & Models

public enum MachOBootError: Error, LocalizedError, Equatable, Sendable {
    case emptyPayload
    case invalidChipId(String)
    case invalidEntryOffset(entryOffset: UInt64, payloadLength: UInt64)
    case invalidAlignment(field: String, value: UInt64, requiredAlignment: UInt64)
    case addressOverflow(String)
    case invalidMachO(String)
    case forbiddenSegmentPresent(String)
    case sparseIOError(operation: String, errnoCode: Int32, detail: String)
    case readbackMismatch(String)
    case kmutilParseError(String)
    case kmutilFailed(exitCode: Int32, stderr: String)

    public var errorDescription: String? {
        switch self {
        case .emptyPayload:
            return "Raw boot payload must not be empty."
        case .invalidChipId(let raw):
            return "Invalid Apple Silicon hexadecimal chip ID: '\(raw)'."
        case .invalidEntryOffset(let entryOffset, let payloadLength):
            return String(
                format: "Entry offset 0x%llx is invalid for payload length 0x%llx (must be 4-byte aligned and in-bounds).",
                entryOffset,
                payloadLength
            )
        case .invalidAlignment(let field, let value, let required):
            return String(
                format: "Field '%@' (0x%llx) must be aligned to 0x%llx.",
                field,
                value,
                required
            )
        case .addressOverflow(let detail):
            return "Mach-O address or offset overflow: \(detail)"
        case .invalidMachO(let detail):
            return "Invalid Mach-O boot object: \(detail)"
        case .forbiddenSegmentPresent(let segment):
            return "Forbidden segment '\(segment)' present in Mach-O boot object (would trigger SPTM / kcbz != 0)."
        case .sparseIOError(let op, let code, let detail):
            return "Sparse Mach-O I/O error during \(op) (errno=\(code)): \(detail)"
        case .readbackMismatch(let detail):
            return "Sparse Mach-O readback verification failed: \(detail)"
        case .kmutilParseError(let detail):
            return "Failed to parse kmutil inspect output: \(detail)"
        case .kmutilFailed(let code, let stderr):
            return "kmutil inspect failed with exit code \(code): \(stderr)"
        }
    }
}

public struct ExpandedMachOBootImage: Equatable, Sendable {
    public let head: Data
    public let zeroHoleLength: UInt64
    public let tail: Data
    public let textExecSize: UInt64

    public var growth: UInt64 { zeroHoleLength }
    public var totalSize: UInt64 {
        UInt64(head.count) + zeroHoleLength + UInt64(tail.count)
    }

    public init(head: Data, zeroHoleLength: UInt64, tail: Data, textExecSize: UInt64) {
        self.head = head
        self.zeroHoleLength = zeroHoleLength
        self.tail = tail
        self.textExecSize = textExecSize
    }
}

public struct SparseMachOWriteResult: Equatable, Sendable {
    public let url: URL
    public let logicalSize: UInt64
    public let allocatedBytes: UInt64
    public let zeroHoleLength: UInt64
    public let headLength: UInt64
    public let tailLength: UInt64

    public init(
        url: URL,
        logicalSize: UInt64,
        allocatedBytes: UInt64,
        zeroHoleLength: UInt64,
        headLength: UInt64,
        tailLength: UInt64
    ) {
        self.url = url
        self.logicalSize = logicalSize
        self.allocatedBytes = allocatedBytes
        self.zeroHoleLength = zeroHoleLength
        self.headLength = headLength
        self.tailLength = tailLength
    }
}

public struct MachOSegmentSummary: Equatable, Sendable {
    public let name: String
    public let vmaddr: UInt64
    public let vmsize: UInt64
    public let fileoff: UInt64
    public let filesize: UInt64
    public let maxprot: UInt32
    public let initprot: UInt32
    public let nsects: UInt32

    public init(
        name: String,
        vmaddr: UInt64,
        vmsize: UInt64,
        fileoff: UInt64,
        filesize: UInt64,
        maxprot: UInt32,
        initprot: UInt32,
        nsects: UInt32
    ) {
        self.name = name
        self.vmaddr = vmaddr
        self.vmsize = vmsize
        self.fileoff = fileoff
        self.filesize = filesize
        self.maxprot = maxprot
        self.initprot = initprot
        self.nsects = nsects
    }
}

public struct MachOLayoutValidation: Equatable, Sendable {
    public let logicalSize: UInt64
    public let vaBase: UInt64
    public let entryPC: UInt64
    public let x16: UInt64
    public let expectedKcev: UInt64
    public let textExecVMAddr: UInt64
    public let textExecFileOff: UInt64
    public let textExecSize: UInt64
    public let hasTextBootExec: Bool
    public let hasDataSptm: Bool
    public let outerUUID: String
    public let kernelUUID: String
    public let prelinkKCIDMatches: Bool
    public let fixupsDataOff: UInt32
    public let fixupsDataSize: UInt32
    public let outerSegments: [MachOSegmentSummary]
    public let kernelSegments: [MachOSegmentSummary]

    public init(
        logicalSize: UInt64,
        vaBase: UInt64,
        entryPC: UInt64,
        x16: UInt64,
        expectedKcev: UInt64,
        textExecVMAddr: UInt64,
        textExecFileOff: UInt64,
        textExecSize: UInt64,
        hasTextBootExec: Bool,
        hasDataSptm: Bool,
        outerUUID: String,
        kernelUUID: String,
        prelinkKCIDMatches: Bool,
        fixupsDataOff: UInt32,
        fixupsDataSize: UInt32,
        outerSegments: [MachOSegmentSummary],
        kernelSegments: [MachOSegmentSummary]
    ) {
        self.logicalSize = logicalSize
        self.vaBase = vaBase
        self.entryPC = entryPC
        self.x16 = x16
        self.expectedKcev = expectedKcev
        self.textExecVMAddr = textExecVMAddr
        self.textExecFileOff = textExecFileOff
        self.textExecSize = textExecSize
        self.hasTextBootExec = hasTextBootExec
        self.hasDataSptm = hasDataSptm
        self.outerUUID = outerUUID
        self.kernelUUID = kernelUUID
        self.prelinkKCIDMatches = prelinkKCIDMatches
        self.fixupsDataOff = fixupsDataOff
        self.fixupsDataSize = fixupsDataSize
        self.outerSegments = outerSegments
        self.kernelSegments = kernelSegments
    }
}

public struct MachOBootProperties: Equatable, Sendable {
    public let kclo: UInt64
    public let kcep: UInt64
    public let kcev: UInt64
    public let kcrf: UInt64
    public let kcrz: UInt64
    public let kcsf: UInt64
    public let kcsz: UInt64
    public let kcxf: UInt64
    public let kcxz: UInt64
    public let kcbf: UInt64
    public let kcbz: UInt64
    public let kcwf: UInt64
    public let kcwz: UInt64
    public let kclf: UInt64
    public let kclz: UInt64
    public let rawValues: [String: UInt64]

    public var disablesSPTM: Bool { kcbz == 0 && kcbf == 0 }

    public init(rawValues: [String: UInt64]) {
        self.rawValues = rawValues
        self.kclo = rawValues["kclo"] ?? 0
        self.kcep = rawValues["kcep"] ?? 0
        self.kcev = rawValues["kcev"] ?? 0
        self.kcrf = rawValues["kcrf"] ?? 0
        self.kcrz = rawValues["kcrz"] ?? 0
        self.kcsf = rawValues["kcsf"] ?? 0
        self.kcsz = rawValues["kcsz"] ?? 0
        self.kcxf = rawValues["kcxf"] ?? 0
        self.kcxz = rawValues["kcxz"] ?? 0
        self.kcbf = rawValues["kcbf"] ?? 0
        self.kcbz = rawValues["kcbz"] ?? 0
        self.kcwf = rawValues["kcwf"] ?? 0
        self.kcwz = rawValues["kcwz"] ?? 0
        self.kclf = rawValues["kclf"] ?? 0
        self.kclz = rawValues["kclz"] ?? 0
    }
}

// MARK: - M4/M5/M6 Mach-O CTXR Execute-Window Boot Object Builder

/// Clean-room MIT implementation of Apple Silicon M4/M5/M6 `MH_FILESET` Mach-O
/// boot object wrapping, CTXR execute-window sparse expansion, and `kmutil`
/// boot-property parsing. Produces byte-for-byte identical output to
/// `tools/boot_entry/m4_macho_boot.py`.
public enum MachOBootObject {
    // MARK: Constants

    public static let pageSize: UInt64 = 0x4000
    public static let textSegmentSize: UInt64 = 0x8000
    public static let prelinkTextSegmentSize: UInt64 = 0x8000
    public static let textExecFileOffset: UInt64 = 0x10000

    public static let defaultEntryOffset: UInt64 = 0x800
    public static let defaultVABase: UInt64 = 0xFFFF_FE00_0700_4000
    public static let defaultSlotBytes: UInt64 = 16 << 20
    public static let defaultWindowBytes: UInt64 = 128 << 20
    public static let defaultWindowAlign: UInt64 = 2 << 20

    public static let mhMagic64: UInt32 = 0xFEED_FACF
    public static let cpuTypeARM64: UInt32 = 0x0100_000C
    public static let cpuSubtypeARM64EKernel: UInt32 = 0xC000_0002

    public static let mhExecute: UInt32 = 2
    public static let mhFileset: UInt32 = 12
    public static let mhNoUndefs: UInt32 = 0x0000_0001
    public static let mhPIE: UInt32 = 0x0020_0000

    public static let lcSymtab: UInt32 = 0x0000_0002
    public static let lcUnixThread: UInt32 = 0x0000_0005
    public static let lcDysymtab: UInt32 = 0x0000_000B
    public static let lcSegment64: UInt32 = 0x0000_0019
    public static let lcUUID: UInt32 = 0x0000_001B
    public static let lcCodeSignature: UInt32 = 0x0000_001D
    public static let lcFunctionStarts: UInt32 = 0x0000_0026
    public static let lcDataInCode: UInt32 = 0x0000_0029
    public static let lcBuildVersion: UInt32 = 0x0000_0032
    public static let lcDyldExportsTrie: UInt32 = 0x8000_0033
    public static let lcDyldChainedFixups: UInt32 = 0x8000_0034
    public static let lcFilesetEntry: UInt32 = 0x8000_0035

    private static let linkeditDataCmds: Set<UInt32> = [
        lcCodeSignature,
        lcFunctionStarts,
        lcDataInCode,
        lcDyldExportsTrie,
        lcDyldChainedFixups,
    ]

    public static let vmProtRead: UInt32 = 0x1
    public static let vmProtWrite: UInt32 = 0x2
    public static let vmProtExecute: UInt32 = 0x4
    public static let vmProtRW: UInt32 = vmProtRead | vmProtWrite
    public static let vmProtRX: UInt32 = vmProtRead | vmProtExecute

    public static let sectionAttrPureInstructions: UInt32 = 0x8000_0000
    public static let sectionAttrSomeInstructions: UInt32 = 0x0000_0400
    public static let textExecSectionFlags: UInt32 =
        sectionAttrPureInstructions | sectionAttrSomeInstructions

    private static let armThreadState64: UInt32 = 6
    private static let armThreadState64Count: UInt32 = 68

    private static let platformMacOS: UInt32 = 1
    private static let macOSVersion15_0_0: UInt32 = 0x000F_0000
    private static let dyldChainedImport: UInt32 = 1

    private static let outerSegmentCount: UInt32 = 6
    private static let kernelEntryID = "com.apple.kernel"

    private static let machHeader64Size = 32
    private static let segmentCmd64Size = 72
    private static let section64Size = 80

    // MARK: Chip Execute-Window Policy

    /// Returns `true` for Apple Silicon SoCs enforcing a hardware CTXR execute
    /// window (`0x8130...0x8FFF` for M4/A18 Pro/M5/M6 and `0x6040...0x6FFF` for
    /// M4 Pro/Max, M5 Pro/Max, ...), and `false` for M1–M3.
    public static func usesExecuteWindow(chipId: UInt32) -> Bool {
        (0x8130...0x8FFF).contains(chipId) || (0x6040...0x6FFF).contains(chipId)
    }

    /// Parses a chip identifier string such as `"0x8132"`, `"8132"`, `"t8132"`, or `"T6041"`.
    public static func parseChipId(_ text: String) throws -> UInt32 {
        var cleaned = text.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !cleaned.isEmpty else {
            throw MachOBootError.invalidChipId(text)
        }
        if cleaned.first == "t" || cleaned.first == "T" {
            cleaned.removeFirst()
        }
        if cleaned.lowercased().hasPrefix("0x") {
            cleaned.removeFirst(2)
        }
        guard !cleaned.isEmpty,
              cleaned.allSatisfy({ $0.isHexDigit }),
              let value = UInt32(cleaned, radix: 16),
              value <= 0xFFFF
        else {
            throw MachOBootError.invalidChipId(text)
        }
        return value
    }

    /// Convenience helper accepting a SoC string like `"t8132"`, `"t6041"`, or `"0x8142"`.
    public static func usesExecuteWindow(socIdentifier: String) throws -> Bool {
        usesExecuteWindow(chipId: try parseChipId(socIdentifier))
    }

    public static func alignUp(_ value: UInt64, to alignment: UInt64) throws -> UInt64 {
        guard alignment > 0 && (alignment & (alignment - 1)) == 0 else {
            throw MachOBootError.invalidAlignment(
                field: "alignment",
                value: value,
                requiredAlignment: alignment
            )
        }
        let (sum, overflow) = value.addingReportingOverflow(alignment - 1)
        if overflow {
            throw MachOBootError.addressOverflow("alignUp overflow for 0x\(String(value, radix: 16))")
        }
        return sum & ~(alignment - 1)
    }

    // MARK: Wrap Raw Binary to MH_FILESET Mach-O

    /// Wraps raw Stage 1 ARM64 code (`m1n1` / `ASIBOOT0`) into an Apple
    /// `MH_FILESET` Mach-O boot object with ZERO `__TEXT_BOOT_EXEC` (`kcbz == 0`).
    public static func wrapRawToMachO(
        _ raw: Data,
        entryOffset: UInt64 = defaultEntryOffset,
        vaBase: UInt64 = defaultVABase
    ) throws -> Data {
        guard !raw.isEmpty else {
            throw MachOBootError.emptyPayload
        }
        let rawLen = UInt64(raw.count)
        guard entryOffset < rawLen, (entryOffset % 4) == 0 else {
            throw MachOBootError.invalidEntryOffset(entryOffset: entryOffset, payloadLength: rawLen)
        }
        guard (vaBase % pageSize) == 0 else {
            throw MachOBootError.invalidAlignment(
                field: "vaBase",
                value: vaBase,
                requiredAlignment: pageSize
            )
        }

        let textOff: UInt64 = 0
        let textSz = textSegmentSize
        let prelinkTextOff = textOff + textSz // 0x8000
        let prelinkTextSz = prelinkTextSegmentSize
        let textExecOff = prelinkTextOff + prelinkTextSz // 0x10000
        let textExecSz = try alignUp(rawLen, to: pageSize)
        let prelinkInfoOff = textExecOff + textExecSz
        let prelinkInfoSz = pageSize
        let dataOff = prelinkInfoOff + prelinkInfoSz
        let dataSz = pageSize
        let linkeditOff = dataOff + dataSz
        let linkeditSz = pageSize
        let totalSize = linkeditOff + linkeditSz

        guard totalSize <= UInt64(UInt32.max) else {
            throw MachOBootError.addressOverflow("Unpadded Mach-O exceeds 32-bit section offset range.")
        }
        let (_, vaOverflow) = vaBase.addingReportingOverflow(totalSize - 1)
        if vaOverflow {
            throw MachOBootError.addressOverflow("vaBase + totalSize overflows 64-bit VA space.")
        }

        let imageVA = vaBase + textExecOff
        let entryPC = imageVA + entryOffset

        let outerUUID = Array(SHA256.hash(data: raw).prefix(16))
        var kernelHashInput = Data("com.apple.kernel:".utf8)
        kernelHashInput.append(raw)
        let kernelUUID = Array(SHA256.hash(data: kernelHashInput).prefix(16))

        let prelinkInfoXML = buildPrelinkInfoPlist(kcidUUID16: outerUUID)
        guard UInt64(prelinkInfoXML.count) <= prelinkInfoSz else {
            throw MachOBootError.invalidMachO("Serialized __PRELINK_INFO plist exceeds 16 KiB.")
        }

        let fixupsBlob = packEmptyChainedFixups(segCount: outerSegmentCount)
        guard UInt64(fixupsBlob.count) <= linkeditSz else {
            throw MachOBootError.invalidMachO("Chained fixups blob exceeds __LINKEDIT size.")
        }

        let outerCmdList: [[UInt8]] = [
            packUUID(outerUUID),
            packBuildVersion(platform: platformMacOS, minos: macOSVersion15_0_0, sdk: macOSVersion15_0_0),
            packUnixThreadARM64(pc: entryPC, x16: imageVA),
            try packLinkeditData(cmd: lcDyldChainedFixups, dataoff: linkeditOff, datasize: UInt64(fixupsBlob.count)),
            try packSegment64(
                segname: "__TEXT",
                vmaddr: vaBase + textOff,
                vmsize: textSz,
                fileoff: textOff,
                filesize: textSz,
                maxprot: vmProtRead,
                initprot: vmProtRead
            ),
            try packSegment64(
                segname: "__PRELINK_TEXT",
                vmaddr: vaBase + prelinkTextOff,
                vmsize: prelinkTextSz,
                fileoff: prelinkTextOff,
                filesize: prelinkTextSz,
                maxprot: vmProtRead,
                initprot: vmProtRead,
                sections: [
                    SectionSpec(
                        sectname: "__text",
                        segname: "__PRELINK_TEXT",
                        addr: vaBase + prelinkTextOff,
                        size: prelinkTextSz,
                        offset: prelinkTextOff,
                        align: 14,
                        flags: textExecSectionFlags
                    )
                ]
            ),
            try packSegment64(
                segname: "__TEXT_EXEC",
                vmaddr: vaBase + textExecOff,
                vmsize: textExecSz,
                fileoff: textExecOff,
                filesize: textExecSz,
                maxprot: vmProtRX,
                initprot: vmProtRX,
                sections: [
                    SectionSpec(
                        sectname: "__text",
                        segname: "__TEXT_EXEC",
                        addr: vaBase + textExecOff,
                        size: textExecSz,
                        offset: textExecOff,
                        align: 14,
                        flags: textExecSectionFlags
                    )
                ]
            ),
            try packSegment64(
                segname: "__PRELINK_INFO",
                vmaddr: vaBase + prelinkInfoOff,
                vmsize: prelinkInfoSz,
                fileoff: prelinkInfoOff,
                filesize: prelinkInfoSz,
                maxprot: vmProtRW,
                initprot: vmProtRW,
                sections: [
                    SectionSpec(
                        sectname: "__info",
                        segname: "__PRELINK_INFO",
                        addr: vaBase + prelinkInfoOff,
                        size: UInt64(prelinkInfoXML.count),
                        offset: prelinkInfoOff,
                        align: 0,
                        flags: 0
                    )
                ]
            ),
            try packSegment64(
                segname: "__DATA",
                vmaddr: vaBase + dataOff,
                vmsize: dataSz,
                fileoff: dataOff,
                filesize: dataSz,
                maxprot: vmProtRW,
                initprot: vmProtRW
            ),
            try packSegment64(
                segname: "__LINKEDIT",
                vmaddr: vaBase + linkeditOff,
                vmsize: linkeditSz,
                fileoff: linkeditOff,
                filesize: linkeditSz,
                maxprot: vmProtRead,
                initprot: vmProtRead
            ),
            try packFilesetEntry(
                vmaddr: vaBase + prelinkTextOff,
                fileoff: prelinkTextOff,
                entryID: kernelEntryID
            ),
        ]

        let outerCmdBytes = outerCmdList.flatMap { $0 }
        let outerHeader = packMachHeader64(
            filetype: mhFileset,
            ncmds: UInt32(outerCmdList.count),
            sizeofcmds: UInt32(outerCmdBytes.count),
            flags: 0
        )
        guard UInt64(outerHeader.count + outerCmdBytes.count) <= textSz else {
            throw MachOBootError.invalidMachO("Outer load commands exceed __TEXT segment.")
        }

        let innerCmdList: [[UInt8]] = [
            try packSegment64(
                segname: "__TEXT",
                vmaddr: vaBase + prelinkTextOff,
                vmsize: prelinkTextSz,
                fileoff: prelinkTextOff,
                filesize: prelinkTextSz,
                maxprot: vmProtRead,
                initprot: vmProtRead
            ),
            try packSegment64(
                segname: "__TEXT_EXEC",
                vmaddr: vaBase + textExecOff,
                vmsize: textExecSz,
                fileoff: textExecOff,
                filesize: textExecSz,
                maxprot: vmProtRX,
                initprot: vmProtRX,
                sections: [
                    SectionSpec(
                        sectname: "__text",
                        segname: "__TEXT_EXEC",
                        addr: vaBase + textExecOff,
                        size: textExecSz,
                        offset: textExecOff,
                        align: 14,
                        flags: textExecSectionFlags
                    )
                ]
            ),
            try packSegment64(
                segname: "__DATA",
                vmaddr: vaBase + dataOff,
                vmsize: dataSz,
                fileoff: dataOff,
                filesize: dataSz,
                maxprot: vmProtRW,
                initprot: vmProtRW
            ),
            try packSegment64(
                segname: "__LINKEDIT",
                vmaddr: vaBase + linkeditOff,
                vmsize: linkeditSz,
                fileoff: linkeditOff,
                filesize: linkeditSz,
                maxprot: vmProtRead,
                initprot: vmProtRead
            ),
            packUUID(kernelUUID),
            packBuildVersion(platform: platformMacOS, minos: macOSVersion15_0_0, sdk: macOSVersion15_0_0),
            packUnixThreadARM64(pc: entryPC, x16: imageVA),
            packEmptySymtab(),
            packEmptyDysymtab(),
        ]

        let innerCmdBytes = innerCmdList.flatMap { $0 }
        let innerHeader = packMachHeader64(
            filetype: mhExecute,
            ncmds: UInt32(innerCmdList.count),
            sizeofcmds: UInt32(innerCmdBytes.count),
            flags: mhNoUndefs | mhPIE
        )
        guard UInt64(innerHeader.count + innerCmdBytes.count) <= prelinkTextSz else {
            throw MachOBootError.invalidMachO("Inner com.apple.kernel load commands exceed __PRELINK_TEXT.")
        }

        var image = [UInt8](repeating: 0, count: Int(totalSize))
        copyBytes(outerHeader, into: &image, at: Int(textOff))
        copyBytes(outerCmdBytes, into: &image, at: Int(textOff) + outerHeader.count)
        copyBytes(innerHeader, into: &image, at: Int(prelinkTextOff))
        copyBytes(innerCmdBytes, into: &image, at: Int(prelinkTextOff) + innerHeader.count)
        raw.withUnsafeBytes { rawPtr in
            if let base = rawPtr.baseAddress {
                let slice = UnsafeBufferPointer(start: base.assumingMemoryBound(to: UInt8.self), count: raw.count)
                image.replaceSubrange(Int(textExecOff)..<(Int(textExecOff) + raw.count), with: slice)
            }
        }
        copyBytes(prelinkInfoXML, into: &image, at: Int(prelinkInfoOff))
        copyBytes(fixupsBlob, into: &image, at: Int(linkeditOff))

        return Data(image)
    }

    // MARK: Expand Execute Window (CTXR)

    /// Expands `__TEXT_EXEC` (`vmsize`/`filesize` and its `__text` section) to
    /// cover `slotBytes + (windowAlign - 0x4000) + windowBytes`, shifting all
    /// subsequent segments, sections, and linkedit offsets in BOTH outer
    /// `MH_FILESET` and inner `com.apple.kernel` Mach-O headers.
    public static func expandExecuteWindow(
        _ macho: Data,
        slotBytes: UInt64 = defaultSlotBytes,
        windowBytes: UInt64 = defaultWindowBytes,
        windowAlign: UInt64 = defaultWindowAlign
    ) throws -> ExpandedMachOBootImage {
        guard slotBytes > 0, (slotBytes % pageSize) == 0 else {
            throw MachOBootError.invalidAlignment(
                field: "slotBytes",
                value: slotBytes,
                requiredAlignment: pageSize
            )
        }
        guard (windowBytes % pageSize) == 0 else {
            throw MachOBootError.invalidAlignment(
                field: "windowBytes",
                value: windowBytes,
                requiredAlignment: pageSize
            )
        }
        guard windowAlign >= pageSize,
              (windowAlign & (windowAlign - 1)) == 0,
              (windowAlign % pageSize) == 0
        else {
            throw MachOBootError.invalidAlignment(
                field: "windowAlign",
                value: windowAlign,
                requiredAlignment: pageSize
            )
        }

        let machoBytes = [UInt8](macho)
        let te = try findOuterTextExec(in: machoBytes)
        guard te.vmsize == te.filesize else {
            throw MachOBootError.invalidMachO("__TEXT_EXEC must be fully file-backed (vmsize == filesize).")
        }
        guard (te.fileoff % pageSize) == 0, (te.filesize % pageSize) == 0 else {
            throw MachOBootError.invalidMachO("__TEXT_EXEC must be 16 KiB aligned.")
        }
        let origTextExecEnd = te.fileoff + te.filesize
        guard origTextExecEnd <= UInt64(machoBytes.count) else {
            throw MachOBootError.invalidMachO("__TEXT_EXEC extends past end of Mach-O buffer.")
        }

        let targetRaw = slotBytes + (windowAlign - pageSize) + windowBytes
        let targetTextExecSize = try alignUp(targetRaw, to: pageSize)
        let growth: UInt64 = targetTextExecSize > te.filesize ? (targetTextExecSize - te.filesize) : 0
        let newTextExecSize = te.filesize + growth

        guard UInt64(machoBytes.count) + growth <= UInt64(UInt32.max) else {
            throw MachOBootError.addressOverflow("Expanded Mach-O size exceeds 32-bit Mach-O offset limit.")
        }

        var head = Array(machoBytes[0..<Int(origTextExecEnd)])
        let tail = Data(machoBytes[Int(origTextExecEnd)..<machoBytes.count])

        if growth > 0 {
            var visited = Set<Int>()
            try patchMachOForGrowth(
                buffer: &head,
                headerOffset: 0,
                origTextExecEnd: origTextExecEnd,
                growth: growth,
                visited: &visited
            )
        }

        return ExpandedMachOBootImage(
            head: Data(head),
            zeroHoleLength: growth,
            tail: tail,
            textExecSize: newTextExecSize
        )
    }

    // MARK: Sparse File Writer with Readback Verification

    /// Writes `head + zeroHole + tail` as a sparse file using `ftruncate` +
    /// `pwrite`, verifies readback via `pread` on `head`, hole boundaries, and
    /// `tail`, then atomically renames into place.
    public static func writeSparse(
        to url: URL,
        head: Data,
        zeroHoleLength: UInt64,
        tail: Data
    ) throws -> SparseMachOWriteResult {
        let parentDir = url.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: parentDir, withIntermediateDirectories: true)

        let headLen = UInt64(head.count)
        let tailLen = UInt64(tail.count)
        let tailOffset = headLen + zeroHoleLength
        let totalSize = tailOffset + tailLen
        guard totalSize <= UInt64(off_t.max) else {
            throw MachOBootError.addressOverflow("Sparse file size exceeds off_t.max.")
        }

        let tmpURL = parentDir.appendingPathComponent(".\(url.lastPathComponent).\(UUID().uuidString).tmp")
        let fd = Darwin.open(tmpURL.path, O_RDWR | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)
        guard fd >= 0 else {
            throw MachOBootError.sparseIOError(
                operation: "open",
                errnoCode: errno,
                detail: String(cString: strerror(errno))
            )
        }

        var closed = false
        func cleanup() {
            if !closed {
                _ = Darwin.close(fd)
                closed = true
            }
            _ = Darwin.unlink(tmpURL.path)
        }

        do {
            _ = Darwin.fchmod(fd, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)

            if Darwin.ftruncate(fd, off_t(totalSize)) != 0 {
                throw MachOBootError.sparseIOError(
                    operation: "ftruncate",
                    errnoCode: errno,
                    detail: String(cString: strerror(errno))
                )
            }

            try pwriteAll(fd: fd, data: head, offset: 0)
            if !tail.isEmpty {
                try pwriteAll(fd: fd, data: tail, offset: off_t(tailOffset))
            }

            if Darwin.fsync(fd) != 0 {
                throw MachOBootError.sparseIOError(
                    operation: "fsync",
                    errnoCode: errno,
                    detail: String(cString: strerror(errno))
                )
            }

            var st = stat()
            if Darwin.fstat(fd, &st) != 0 {
                throw MachOBootError.sparseIOError(
                    operation: "fstat",
                    errnoCode: errno,
                    detail: String(cString: strerror(errno))
                )
            }
            guard UInt64(st.st_size) == totalSize else {
                throw MachOBootError.readbackMismatch(
                    "Logical size mismatch: expected \(totalSize), got \(st.st_size)."
                )
            }

            let readHead = try preadExact(fd: fd, length: head.count, offset: 0)
            guard readHead == head else {
                throw MachOBootError.readbackMismatch("Head region bytes did not match after pwrite.")
            }

            if !tail.isEmpty {
                let readTail = try preadExact(fd: fd, length: tail.count, offset: off_t(tailOffset))
                guard readTail == tail else {
                    throw MachOBootError.readbackMismatch("Tail region bytes did not match after pwrite.")
                }
            }

            if zeroHoleLength > 0 {
                let probeLen = Int(min(UInt64(4096), zeroHoleLength))
                let expectedZeros = Data(repeating: 0, count: probeLen)
                let midOffset = headLen + (zeroHoleLength / 2) - UInt64(probeLen / 2)
                let endOffset = tailOffset - UInt64(probeLen)
                let probeOffsets = Array(Set([
                    headLen,
                    max(headLen, min(midOffset, endOffset)),
                    endOffset,
                ])).sorted()
                for poff in probeOffsets {
                    let probe = try preadExact(fd: fd, length: probeLen, offset: off_t(poff))
                    guard probe == expectedZeros else {
                        throw MachOBootError.readbackMismatch(
                            String(format: "Sparse zero hole non-zero at offset 0x%llx.", poff)
                        )
                    }
                }
            }

            let allocatedBytes = UInt64(max(Int64(0), st.st_blocks)) * 512

            if Darwin.close(fd) != 0 {
                closed = true
                throw MachOBootError.sparseIOError(
                    operation: "close",
                    errnoCode: errno,
                    detail: String(cString: strerror(errno))
                )
            }
            closed = true

            if Darwin.rename(tmpURL.path, url.path) != 0 {
                throw MachOBootError.sparseIOError(
                    operation: "rename",
                    errnoCode: errno,
                    detail: String(cString: strerror(errno))
                )
            }

            return SparseMachOWriteResult(
                url: url,
                logicalSize: totalSize,
                allocatedBytes: allocatedBytes,
                zeroHoleLength: zeroHoleLength,
                headLength: headLen,
                tailLength: tailLen
            )
        } catch {
            cleanup()
            throw error
        }
    }

    public static func writeSparse(
        _ expanded: ExpandedMachOBootImage,
        to url: URL
    ) throws -> SparseMachOWriteResult {
        try writeSparse(
            to: url,
            head: expanded.head,
            zeroHoleLength: expanded.zeroHoleLength,
            tail: expanded.tail
        )
    }

    // MARK: Layout Validation (Sparse-Safe)

    /// Validates an on-disk Mach-O boot object without reading the sparse zero hole.
    public static func validateLayout(at url: URL) throws -> MachOLayoutValidation {
        let fd = Darwin.open(url.path, O_RDONLY)
        guard fd >= 0 else {
            throw MachOBootError.sparseIOError(
                operation: "open(readonly)",
                errnoCode: errno,
                detail: String(cString: strerror(errno))
            )
        }
        defer { _ = Darwin.close(fd) }

        var st = stat()
        guard Darwin.fstat(fd, &st) == 0 else {
            throw MachOBootError.sparseIOError(
                operation: "fstat",
                errnoCode: errno,
                detail: String(cString: strerror(errno))
            )
        }
        let logicalSize = UInt64(max(Int64(0), st.st_size))
        return try validateWithReader(logicalSize: logicalSize) { offset, length in
            guard offset + UInt64(length) <= logicalSize else {
                throw MachOBootError.invalidMachO("Read range out of file bounds.")
            }
            return try preadExact(fd: fd, length: length, offset: off_t(offset))
        }
    }

    /// Validates an in-memory Mach-O boot object.
    public static func validateLayout(data: Data) throws -> MachOLayoutValidation {
        let bytes = [UInt8](data)
        let logicalSize = UInt64(bytes.count)
        return try validateWithReader(logicalSize: logicalSize) { offset, length in
            guard offset + UInt64(length) <= logicalSize else {
                throw MachOBootError.invalidMachO("Read range out of buffer bounds.")
            }
            return Data(bytes[Int(offset)..<(Int(offset) + length)])
        }
    }

    // MARK: kmutil Inspect Integration

    /// Parses the key/value block emitted by
    /// `kmutil inspect -z -B <path> --show-mach-boot-properties`.
    public static func parseKmutilInspect(_ output: String) throws -> MachOBootProperties {
        var props: [String: UInt64] = [:]
        var inBlock = false

        for line in output.split(whereSeparator: \.isNewline) {
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            if trimmed == "{" {
                inBlock = true
                continue
            }
            if trimmed == "}" && inBlock {
                inBlock = false
                continue
            }
            if inBlock || trimmed.contains(":") {
                let parts = trimmed.split(separator: ":", maxSplits: 1)
                guard parts.count == 2 else { continue }
                let key = parts[0].trimmingCharacters(in: .whitespaces)
                let valStr = parts[1].trimmingCharacters(in: .whitespaces)
                guard !key.isEmpty,
                      key.allSatisfy({ $0.isLetter || $0.isNumber || $0 == "_" })
                else {
                    continue
                }
                if valStr.lowercased().hasPrefix("0x") {
                    if let parsed = UInt64(valStr.dropFirst(2), radix: 16) {
                        props[key] = parsed
                    }
                } else if let parsed = UInt64(valStr, radix: 10) {
                    props[key] = parsed
                }
            }
        }

        guard !props.isEmpty else {
            throw MachOBootError.kmutilParseError("No Mach-O boot properties found in output.")
        }
        return MachOBootProperties(rawValues: props)
    }

    /// Invokes `/usr/bin/kmutil inspect -z -B <url> --show-mach-boot-properties`
    /// and returns parsed `MachOBootProperties`.
    public static func inspectWithKmutil(
        at url: URL,
        kmutilPath: String = "/usr/bin/kmutil"
    ) throws -> MachOBootProperties {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: kmutilPath)
        process.arguments = ["inspect", "-z", "-B", url.path, "--show-mach-boot-properties"]

        let stdoutPipe = Pipe()
        let stderrPipe = Pipe()
        process.standardOutput = stdoutPipe
        process.standardError = stderrPipe

        try process.run()
        let stdoutData = stdoutPipe.fileHandleForReading.readDataToEndOfFile()
        let stderrData = stderrPipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()

        let stdoutStr = String(decoding: stdoutData, as: UTF8.self)
        let stderrStr = String(decoding: stderrData, as: UTF8.self)

        guard process.terminationStatus == 0 else {
            throw MachOBootError.kmutilFailed(exitCode: process.terminationStatus, stderr: stderrStr)
        }
        return try parseKmutilInspect(stdoutStr)
    }

    // MARK: - Private Mach-O Packing & Patching Internals

    private struct SectionSpec {
        let sectname: String
        let segname: String
        let addr: UInt64
        let size: UInt64
        let offset: UInt64
        let align: UInt32
        let flags: UInt32
    }

    private struct TextExecSpan {
        let vmaddr: UInt64
        let vmsize: UInt64
        let fileoff: UInt64
        let filesize: UInt64
    }

    private struct ParsedMachO {
        let segments: [MachOSegmentSummary]
        let sections: [String: (addr: UInt64, size: UInt64, offset: UInt32, flags: UInt32)]
        let filesetEntries: [String: (vmaddr: UInt64, fileoff: UInt64)]
        let uuid: [UInt8]?
        let entryPC: UInt64?
        let x16: UInt64?
        let fixups: (dataoff: UInt32, datasize: UInt32)?
    }

    private static func appendLE(_ value: UInt32, to out: inout [UInt8]) {
        var v = value.littleEndian
        withUnsafeBytes(of: &v) { out.append(contentsOf: $0) }
    }

    private static func appendLE(_ value: UInt64, to out: inout [UInt8]) {
        var v = value.littleEndian
        withUnsafeBytes(of: &v) { out.append(contentsOf: $0) }
    }

    private static func readUInt32LE(_ buf: [UInt8], at offset: Int) -> UInt32 {
        UInt32(buf[offset])
            | (UInt32(buf[offset + 1]) << 8)
            | (UInt32(buf[offset + 2]) << 16)
            | (UInt32(buf[offset + 3]) << 24)
    }

    private static func readUInt64LE(_ buf: [UInt8], at offset: Int) -> UInt64 {
        let lo = UInt64(readUInt32LE(buf, at: offset))
        let hi = UInt64(readUInt32LE(buf, at: offset + 4))
        return lo | (hi << 32)
    }

    private static func writeUInt32LE(_ value: UInt32, into buf: inout [UInt8], at offset: Int) {
        buf[offset] = UInt8(truncatingIfNeeded: value)
        buf[offset + 1] = UInt8(truncatingIfNeeded: value >> 8)
        buf[offset + 2] = UInt8(truncatingIfNeeded: value >> 16)
        buf[offset + 3] = UInt8(truncatingIfNeeded: value >> 24)
    }

    private static func writeUInt64LE(_ value: UInt64, into buf: inout [UInt8], at offset: Int) {
        writeUInt32LE(UInt32(truncatingIfNeeded: value), into: &buf, at: offset)
        writeUInt32LE(UInt32(truncatingIfNeeded: value >> 32), into: &buf, at: offset + 4)
    }

    private static func copyBytes(_ src: [UInt8], into dst: inout [UInt8], at offset: Int) {
        dst.replaceSubrange(offset..<(offset + src.count), with: src)
    }

    private static func pad16(_ name: String) throws -> [UInt8] {
        let utf8 = Array(name.utf8)
        guard utf8.count <= 16 else {
            throw MachOBootError.invalidMachO("Mach-O identifier '\(name)' exceeds 16 bytes.")
        }
        return utf8 + [UInt8](repeating: 0, count: 16 - utf8.count)
    }

    private static func readCString(_ buf: [UInt8], offset: Int, maxLength: Int) -> String {
        let end = min(buf.count, offset + maxLength)
        var bytes: [UInt8] = []
        bytes.reserveCapacity(end - offset)
        for i in offset..<end {
            if buf[i] == 0 { break }
            bytes.append(buf[i])
        }
        return String(decoding: bytes, as: UTF8.self)
    }

    private static func formatUUID(_ bytes: [UInt8]) -> String {
        precondition(bytes.count == 16)
        let hex = bytes.map { String(format: "%02X", $0) }
        return "\(hex[0...3].joined())-\(hex[4...5].joined())-\(hex[6...7].joined())-\(hex[8...9].joined())-\(hex[10...15].joined())"
    }

    private static func packMachHeader64(
        filetype: UInt32,
        ncmds: UInt32,
        sizeofcmds: UInt32,
        flags: UInt32
    ) -> [UInt8] {
        var out: [UInt8] = []
        out.reserveCapacity(machHeader64Size)
        appendLE(mhMagic64, to: &out)
        appendLE(cpuTypeARM64, to: &out)
        appendLE(cpuSubtypeARM64EKernel, to: &out)
        appendLE(filetype, to: &out)
        appendLE(ncmds, to: &out)
        appendLE(sizeofcmds, to: &out)
        appendLE(flags, to: &out)
        appendLE(UInt32(0), to: &out)
        return out
    }

    private static func packSegment64(
        segname: String,
        vmaddr: UInt64,
        vmsize: UInt64,
        fileoff: UInt64,
        filesize: UInt64,
        maxprot: UInt32,
        initprot: UInt32,
        sections: [SectionSpec] = [],
        flags: UInt32 = 0
    ) throws -> [UInt8] {
        let cmdsize = UInt32(segmentCmd64Size + section64Size * sections.count)
        var out: [UInt8] = []
        out.reserveCapacity(Int(cmdsize))
        appendLE(lcSegment64, to: &out)
        appendLE(cmdsize, to: &out)
        out.append(contentsOf: try pad16(segname))
        appendLE(vmaddr, to: &out)
        appendLE(vmsize, to: &out)
        appendLE(fileoff, to: &out)
        appendLE(filesize, to: &out)
        appendLE(maxprot, to: &out)
        appendLE(initprot, to: &out)
        appendLE(UInt32(sections.count), to: &out)
        appendLE(flags, to: &out)

        for sec in sections {
            guard sec.offset <= UInt64(UInt32.max) else {
                throw MachOBootError.addressOverflow("Section offset exceeds uint32 range.")
            }
            out.append(contentsOf: try pad16(sec.sectname))
            out.append(contentsOf: try pad16(sec.segname))
            appendLE(sec.addr, to: &out)
            appendLE(sec.size, to: &out)
            appendLE(UInt32(sec.offset), to: &out)
            appendLE(sec.align, to: &out)
            appendLE(UInt32(0), to: &out) // reloff
            appendLE(UInt32(0), to: &out) // nreloc
            appendLE(sec.flags, to: &out)
            appendLE(UInt32(0), to: &out) // reserved1
            appendLE(UInt32(0), to: &out) // reserved2
            appendLE(UInt32(0), to: &out) // reserved3
        }
        return out
    }

    private static func packUUID(_ digest16: [UInt8]) -> [UInt8] {
        var out: [UInt8] = []
        out.reserveCapacity(24)
        appendLE(lcUUID, to: &out)
        appendLE(UInt32(24), to: &out)
        out.append(contentsOf: digest16)
        return out
    }

    private static func packBuildVersion(platform: UInt32, minos: UInt32, sdk: UInt32) -> [UInt8] {
        var out: [UInt8] = []
        out.reserveCapacity(24)
        appendLE(lcBuildVersion, to: &out)
        appendLE(UInt32(24), to: &out)
        appendLE(platform, to: &out)
        appendLE(minos, to: &out)
        appendLE(sdk, to: &out)
        appendLE(UInt32(0), to: &out) // ntools
        return out
    }

    private static func packUnixThreadARM64(pc: UInt64, x16: UInt64) -> [UInt8] {
        let stateBytes = Int(armThreadState64Count) * 4 // 272 bytes
        var out: [UInt8] = []
        out.reserveCapacity(16 + stateBytes)
        appendLE(lcUnixThread, to: &out)
        appendLE(UInt32(16 + stateBytes), to: &out)
        appendLE(armThreadState64, to: &out)
        appendLE(armThreadState64Count, to: &out)
        for reg in 0..<29 {
            appendLE(reg == 16 ? x16 : UInt64(0), to: &out)
        }
        appendLE(UInt64(0), to: &out) // fp
        appendLE(UInt64(0), to: &out) // lr
        appendLE(UInt64(0), to: &out) // sp
        appendLE(pc, to: &out)        // pc
        appendLE(UInt32(0), to: &out) // cpsr
        appendLE(UInt32(0), to: &out) // pad
        return out
    }

    private static func packFilesetEntry(vmaddr: UInt64, fileoff: UInt64, entryID: String) throws -> [UInt8] {
        var nameBytes = Array(entryID.utf8)
        nameBytes.append(0)
        let cmdsize = Int(try alignUp(UInt64(32 + nameBytes.count), to: 8))
        var out: [UInt8] = []
        out.reserveCapacity(cmdsize)
        appendLE(lcFilesetEntry, to: &out)
        appendLE(UInt32(cmdsize), to: &out)
        appendLE(vmaddr, to: &out)
        appendLE(fileoff, to: &out)
        appendLE(UInt32(32), to: &out) // entry_id.offset
        appendLE(UInt32(0), to: &out)  // reserved
        out.append(contentsOf: nameBytes)
        if out.count < cmdsize {
            out.append(contentsOf: [UInt8](repeating: 0, count: cmdsize - out.count))
        }
        return out
    }

    private static func packLinkeditData(cmd: UInt32, dataoff: UInt64, datasize: UInt64) throws -> [UInt8] {
        guard dataoff <= UInt64(UInt32.max), datasize <= UInt64(UInt32.max) else {
            throw MachOBootError.addressOverflow("Linkedit data command range exceeds uint32.")
        }
        var out: [UInt8] = []
        out.reserveCapacity(16)
        appendLE(cmd, to: &out)
        appendLE(UInt32(16), to: &out)
        appendLE(UInt32(dataoff), to: &out)
        appendLE(UInt32(datasize), to: &out)
        return out
    }

    private static func packEmptySymtab() -> [UInt8] {
        var out: [UInt8] = []
        out.reserveCapacity(24)
        appendLE(lcSymtab, to: &out)
        appendLE(UInt32(24), to: &out)
        for _ in 0..<4 { appendLE(UInt32(0), to: &out) }
        return out
    }

    private static func packEmptyDysymtab() -> [UInt8] {
        var out: [UInt8] = []
        out.reserveCapacity(80)
        appendLE(lcDysymtab, to: &out)
        appendLE(UInt32(80), to: &out)
        for _ in 0..<18 { appendLE(UInt32(0), to: &out) }
        return out
    }

    private static func packEmptyChainedFixups(segCount: UInt32) -> [UInt8] {
        let startsOffset: UInt32 = 32
        let startsLen = 4 + 4 * Int(segCount)
        let importsOffset = UInt32(((Int(startsOffset) + startsLen) + 7) & ~7)
        let symbolsOffset = importsOffset

        var out: [UInt8] = []
        out.reserveCapacity(Int(symbolsOffset) + 8)
        appendLE(UInt32(0), to: &out)         // fixups_version
        appendLE(startsOffset, to: &out)      // starts_offset
        appendLE(importsOffset, to: &out)     // imports_offset
        appendLE(symbolsOffset, to: &out)     // symbols_offset
        appendLE(UInt32(0), to: &out)         // imports_count
        appendLE(dyldChainedImport, to: &out) // imports_format
        appendLE(UInt32(0), to: &out)         // symbols_format
        while out.count < Int(startsOffset) { out.append(0) }

        appendLE(segCount, to: &out)
        for _ in 0..<segCount { appendLE(UInt32(0), to: &out) }
        while out.count < Int(symbolsOffset) { out.append(0) }
        out.append(contentsOf: [UInt8](repeating: 0, count: 8))
        return out
    }

    private static func buildPrelinkInfoPlist(kcidUUID16: [UInt8]) -> [UInt8] {
        let b64 = Data(kcidUUID16).base64EncodedString()
        let xml = """
        <?xml version="1.0" encoding="UTF-8"?>
        <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
        <plist version="1.0">
        <dict>
        \t<key>_PrelinkInfoDictionary</key>
        \t<array/>
        \t<key>_PrelinkKCID</key>
        \t<data>
        \t\(b64)
        \t</data>
        </dict>
        </plist>

        """
        return Array(xml.utf8)
    }

    private static func findOuterTextExec(in bytes: [UInt8]) throws -> TextExecSpan {
        guard bytes.count >= machHeader64Size else {
            throw MachOBootError.invalidMachO("Buffer smaller than mach_header_64.")
        }
        let magic = readUInt32LE(bytes, at: 0)
        let cputype = readUInt32LE(bytes, at: 4)
        let filetype = readUInt32LE(bytes, at: 12)
        let ncmds = readUInt32LE(bytes, at: 16)
        let sizeofcmds = readUInt32LE(bytes, at: 20)

        guard magic == mhMagic64 else {
            throw MachOBootError.invalidMachO("Expected MH_MAGIC_64.")
        }
        guard cputype == cpuTypeARM64 else {
            throw MachOBootError.invalidMachO("Expected CPU_TYPE_ARM64.")
        }
        guard filetype == mhFileset else {
            throw MachOBootError.invalidMachO("Expected MH_FILESET (12), got \(filetype).")
        }
        let endCmds = machHeader64Size + Int(sizeofcmds)
        guard endCmds <= bytes.count else {
            throw MachOBootError.invalidMachO("Load commands extend past end of Mach-O.")
        }

        var pos = machHeader64Size
        var found: TextExecSpan?

        for _ in 0..<ncmds {
            guard pos + 8 <= endCmds else {
                throw MachOBootError.invalidMachO("Truncated load command.")
            }
            let cmd = readUInt32LE(bytes, at: pos)
            let cmdsize = Int(readUInt32LE(bytes, at: pos + 4))
            guard cmdsize >= 8, (cmdsize % 4) == 0, pos + cmdsize <= endCmds else {
                throw MachOBootError.invalidMachO("Invalid load command size \(cmdsize).")
            }
            if cmd == lcSegment64 {
                guard cmdsize >= segmentCmd64Size else {
                    throw MachOBootError.invalidMachO("Truncated LC_SEGMENT_64.")
                }
                let segname = readCString(bytes, offset: pos + 8, maxLength: 16)
                if segname == "__TEXT_BOOT_EXEC" {
                    throw MachOBootError.forbiddenSegmentPresent("__TEXT_BOOT_EXEC")
                }
                if segname == "__TEXT_EXEC" {
                    found = TextExecSpan(
                        vmaddr: readUInt64LE(bytes, at: pos + 24),
                        vmsize: readUInt64LE(bytes, at: pos + 32),
                        fileoff: readUInt64LE(bytes, at: pos + 40),
                        filesize: readUInt64LE(bytes, at: pos + 48)
                    )
                }
            }
            pos += cmdsize
        }

        guard let span = found else {
            throw MachOBootError.invalidMachO("Outer MH_FILESET is missing __TEXT_EXEC.")
        }
        return span
    }

    private static func patchMachOForGrowth(
        buffer: inout [UInt8],
        headerOffset: Int,
        origTextExecEnd: UInt64,
        growth: UInt64,
        visited: inout Set<Int>
    ) throws {
        if visited.contains(headerOffset) { return }
        visited.insert(headerOffset)

        guard headerOffset + machHeader64Size <= buffer.count else {
            throw MachOBootError.invalidMachO("Header offset out of head buffer bounds.")
        }
        guard readUInt32LE(buffer, at: headerOffset) == mhMagic64 else {
            throw MachOBootError.invalidMachO("Invalid MH_MAGIC_64 at nested header.")
        }
        let ncmds = readUInt32LE(buffer, at: headerOffset + 16)
        let sizeofcmds = Int(readUInt32LE(buffer, at: headerOffset + 20))
        let endCmds = headerOffset + machHeader64Size + sizeofcmds
        guard endCmds <= buffer.count else {
            throw MachOBootError.invalidMachO("Nested load commands exceed head buffer.")
        }

        var pos = headerOffset + machHeader64Size
        var nestedOffsets: [Int] = []

        for _ in 0..<ncmds {
            guard pos + 8 <= endCmds else {
                throw MachOBootError.invalidMachO("Truncated load command during patch.")
            }
            let cmd = readUInt32LE(buffer, at: pos)
            let cmdsize = Int(readUInt32LE(buffer, at: pos + 4))
            guard cmdsize >= 8, pos + cmdsize <= endCmds else {
                throw MachOBootError.invalidMachO("Invalid load command size during patch.")
            }

            if cmd == lcSegment64 {
                guard cmdsize >= segmentCmd64Size else {
                    throw MachOBootError.invalidMachO("Truncated LC_SEGMENT_64 during patch.")
                }
                let segname = readCString(buffer, offset: pos + 8, maxLength: 16)
                if segname == "__TEXT_BOOT_EXEC" {
                    throw MachOBootError.forbiddenSegmentPresent("__TEXT_BOOT_EXEC")
                }
                let vmaddr = readUInt64LE(buffer, at: pos + 24)
                let vmsize = readUInt64LE(buffer, at: pos + 32)
                let fileoff = readUInt64LE(buffer, at: pos + 40)
                let filesize = readUInt64LE(buffer, at: pos + 48)
                let nsects = Int(readUInt32LE(buffer, at: pos + 64))
                guard segmentCmd64Size + nsects * section64Size <= cmdsize else {
                    throw MachOBootError.invalidMachO("Section table overflows LC_SEGMENT_64.")
                }

                if segname == "__TEXT_EXEC" {
                    let newVmsize = vmsize + growth
                    let newFilesize = filesize + growth
                    let (_, vmOv) = vmaddr.addingReportingOverflow(newVmsize - 1)
                    if vmOv {
                        throw MachOBootError.addressOverflow("__TEXT_EXEC VA overflow.")
                    }
                    writeUInt64LE(newVmsize, into: &buffer, at: pos + 32)
                    writeUInt64LE(newFilesize, into: &buffer, at: pos + 48)

                    var secPos = pos + segmentCmd64Size
                    for _ in 0..<nsects {
                        let sectname = readCString(buffer, offset: secPos, maxLength: 16)
                        if sectname == "__text" {
                            let saddr = readUInt64LE(buffer, at: secPos + 32)
                            let ssize = readUInt64LE(buffer, at: secPos + 40)
                            let newSize = ssize + growth
                            guard saddr + newSize <= vmaddr + newVmsize else {
                                throw MachOBootError.invalidMachO("__TEXT_EXEC,__text overflows segment.")
                            }
                            writeUInt64LE(newSize, into: &buffer, at: secPos + 40)
                        }
                        secPos += section64Size
                    }
                } else if fileoff >= origTextExecEnd {
                    let newVmaddr = vmaddr + growth
                    let newFileoff = fileoff + growth
                    if vmsize > 0 {
                        let (_, vmOv) = newVmaddr.addingReportingOverflow(vmsize - 1)
                        if vmOv {
                            throw MachOBootError.addressOverflow("Shifted segment '\(segname)' VA overflow.")
                        }
                    }
                    writeUInt64LE(newVmaddr, into: &buffer, at: pos + 24)
                    writeUInt64LE(newFileoff, into: &buffer, at: pos + 40)

                    var secPos = pos + segmentCmd64Size
                    for _ in 0..<nsects {
                        let saddr = readUInt64LE(buffer, at: secPos + 32)
                        let soff = UInt64(readUInt32LE(buffer, at: secPos + 48))
                        writeUInt64LE(saddr + growth, into: &buffer, at: secPos + 32)
                        if soff != 0 {
                            let newSoff = soff + growth
                            guard newSoff <= UInt64(UInt32.max) else {
                                throw MachOBootError.addressOverflow("Shifted section offset exceeds uint32.")
                            }
                            writeUInt32LE(UInt32(newSoff), into: &buffer, at: secPos + 48)
                        }
                        secPos += section64Size
                    }
                }
            } else if linkeditDataCmds.contains(cmd) {
                let dataoff = UInt64(readUInt32LE(buffer, at: pos + 8))
                if dataoff != 0 && dataoff >= origTextExecEnd {
                    let newOff = dataoff + growth
                    guard newOff <= UInt64(UInt32.max) else {
                        throw MachOBootError.addressOverflow("Shifted linkedit dataoff exceeds uint32.")
                    }
                    writeUInt32LE(UInt32(newOff), into: &buffer, at: pos + 8)
                }
            } else if cmd == lcSymtab {
                for fieldOff in [8, 16] {
                    let val = UInt64(readUInt32LE(buffer, at: pos + fieldOff))
                    if val != 0 && val >= origTextExecEnd {
                        let newVal = val + growth
                        guard newVal <= UInt64(UInt32.max) else {
                            throw MachOBootError.addressOverflow("Shifted LC_SYMTAB offset exceeds uint32.")
                        }
                        writeUInt32LE(UInt32(newVal), into: &buffer, at: pos + fieldOff)
                    }
                }
            } else if cmd == lcDysymtab {
                for fieldOff in [32, 40, 48, 56, 64, 72] {
                    let val = UInt64(readUInt32LE(buffer, at: pos + fieldOff))
                    if val != 0 && val >= origTextExecEnd {
                        let newVal = val + growth
                        guard newVal <= UInt64(UInt32.max) else {
                            throw MachOBootError.addressOverflow("Shifted LC_DYSYMTAB offset exceeds uint32.")
                        }
                        writeUInt32LE(UInt32(newVal), into: &buffer, at: pos + fieldOff)
                    }
                }
            } else if cmd == lcFilesetEntry {
                let evmaddr = readUInt64LE(buffer, at: pos + 8)
                let efileoff = readUInt64LE(buffer, at: pos + 16)
                if efileoff >= origTextExecEnd {
                    writeUInt64LE(evmaddr + growth, into: &buffer, at: pos + 8)
                    writeUInt64LE(efileoff + growth, into: &buffer, at: pos + 16)
                } else {
                    nestedOffsets.append(Int(efileoff))
                }
            }

            pos += cmdsize
        }

        for nestedOff in nestedOffsets {
            try patchMachOForGrowth(
                buffer: &buffer,
                headerOffset: nestedOff,
                origTextExecEnd: origTextExecEnd,
                growth: growth,
                visited: &visited
            )
        }
    }

    private static func parseMachOSlice(
        _ bytes: [UInt8],
        headerOffset: Int,
        expectedFiletype: UInt32
    ) throws -> ParsedMachO {
        guard headerOffset + machHeader64Size <= bytes.count else {
            throw MachOBootError.invalidMachO("Header offset out of bounds.")
        }
        let magic = readUInt32LE(bytes, at: headerOffset)
        let cputype = readUInt32LE(bytes, at: headerOffset + 4)
        let cpusubtype = readUInt32LE(bytes, at: headerOffset + 8)
        let filetype = readUInt32LE(bytes, at: headerOffset + 12)
        let ncmds = readUInt32LE(bytes, at: headerOffset + 16)
        let sizeofcmds = Int(readUInt32LE(bytes, at: headerOffset + 20))

        guard magic == mhMagic64 else {
            throw MachOBootError.invalidMachO("Invalid Mach-O magic.")
        }
        guard cputype == cpuTypeARM64 else {
            throw MachOBootError.invalidMachO("Invalid cputype (expected ARM64).")
        }
        guard cpusubtype == cpuSubtypeARM64EKernel else {
            throw MachOBootError.invalidMachO("Expected CPU_SUBTYPE_ARM64E_KERNEL (0xC0000002).")
        }
        guard filetype == expectedFiletype else {
            throw MachOBootError.invalidMachO("Expected filetype \(expectedFiletype), got \(filetype).")
        }

        let endCmds = headerOffset + machHeader64Size + sizeofcmds
        guard endCmds <= bytes.count else {
            throw MachOBootError.invalidMachO("Load commands extend past header slice.")
        }

        var segments: [MachOSegmentSummary] = []
        var sections: [String: (addr: UInt64, size: UInt64, offset: UInt32, flags: UInt32)] = [:]
        var filesetEntries: [String: (vmaddr: UInt64, fileoff: UInt64)] = [:]
        var uuidBytes: [UInt8]?
        var entryPC: UInt64?
        var x16: UInt64?
        var fixups: (dataoff: UInt32, datasize: UInt32)?

        var pos = headerOffset + machHeader64Size
        for _ in 0..<ncmds {
            guard pos + 8 <= endCmds else {
                throw MachOBootError.invalidMachO("Truncated load command.")
            }
            let cmd = readUInt32LE(bytes, at: pos)
            let cmdsize = Int(readUInt32LE(bytes, at: pos + 4))
            guard cmdsize >= 8, pos + cmdsize <= endCmds else {
                throw MachOBootError.invalidMachO("Invalid load command size \(cmdsize).")
            }

            switch cmd {
            case lcSegment64:
                let segname = readCString(bytes, offset: pos + 8, maxLength: 16)
                let vmaddr = readUInt64LE(bytes, at: pos + 24)
                let vmsize = readUInt64LE(bytes, at: pos + 32)
                let fileoff = readUInt64LE(bytes, at: pos + 40)
                let filesize = readUInt64LE(bytes, at: pos + 48)
                let maxprot = readUInt32LE(bytes, at: pos + 56)
                let initprot = readUInt32LE(bytes, at: pos + 60)
                let nsects = readUInt32LE(bytes, at: pos + 64)
                segments.append(
                    MachOSegmentSummary(
                        name: segname,
                        vmaddr: vmaddr,
                        vmsize: vmsize,
                        fileoff: fileoff,
                        filesize: filesize,
                        maxprot: maxprot,
                        initprot: initprot,
                        nsects: nsects
                    )
                )
                var secPos = pos + segmentCmd64Size
                for _ in 0..<Int(nsects) {
                    let sectname = readCString(bytes, offset: secPos, maxLength: 16)
                    let saddr = readUInt64LE(bytes, at: secPos + 32)
                    let ssize = readUInt64LE(bytes, at: secPos + 40)
                    let soff = readUInt32LE(bytes, at: secPos + 48)
                    let sflags = readUInt32LE(bytes, at: secPos + 64)
                    sections["\(segname),\(sectname)"] = (saddr, ssize, soff, sflags)
                    secPos += section64Size
                }
            case lcUUID:
                guard cmdsize == 24 else {
                    throw MachOBootError.invalidMachO("Invalid LC_UUID size.")
                }
                uuidBytes = Array(bytes[(pos + 8)..<(pos + 24)])
            case lcUnixThread:
                guard cmdsize >= 16 + Int(armThreadState64Count) * 4 else {
                    throw MachOBootError.invalidMachO("Truncated LC_UNIXTHREAD.")
                }
                let flavor = readUInt32LE(bytes, at: pos + 8)
                let count = readUInt32LE(bytes, at: pos + 12)
                guard flavor == armThreadState64 && count == armThreadState64Count else {
                    throw MachOBootError.invalidMachO("Unexpected ARM64 thread state flavor/count.")
                }
                x16 = readUInt64LE(bytes, at: pos + 16 + 16 * 8)
                entryPC = readUInt64LE(bytes, at: pos + 16 + 32 * 8)
            case lcDyldChainedFixups:
                fixups = (readUInt32LE(bytes, at: pos + 8), readUInt32LE(bytes, at: pos + 12))
            case lcFilesetEntry:
                let evmaddr = readUInt64LE(bytes, at: pos + 8)
                let efileoff = readUInt64LE(bytes, at: pos + 16)
                let strOff = Int(readUInt32LE(bytes, at: pos + 24))
                let name = readCString(bytes, offset: pos + strOff, maxLength: cmdsize - strOff)
                filesetEntries[name] = (evmaddr, efileoff)
            default:
                break
            }

            pos += cmdsize
        }

        return ParsedMachO(
            segments: segments,
            sections: sections,
            filesetEntries: filesetEntries,
            uuid: uuidBytes,
            entryPC: entryPC,
            x16: x16,
            fixups: fixups
        )
    }

    private static func validateWithReader(
        logicalSize: UInt64,
        readRange: (UInt64, Int) throws -> Data
    ) throws -> MachOLayoutValidation {
        guard logicalSize >= textExecFileOffset else {
            throw MachOBootError.invalidMachO("Mach-O smaller than 0x10000 header area.")
        }
        let headerBytes = [UInt8](try readRange(0, Int(textExecFileOffset)))
        let outer = try parseMachOSlice(headerBytes, headerOffset: 0, expectedFiletype: mhFileset)
        let segByName = Dictionary(uniqueKeysWithValues: outer.segments.map { ($0.name, $0) })

        if segByName["__TEXT_BOOT_EXEC"] != nil {
            throw MachOBootError.forbiddenSegmentPresent("__TEXT_BOOT_EXEC")
        }
        if segByName["__DATA_SPTM"] != nil {
            throw MachOBootError.forbiddenSegmentPresent("__DATA_SPTM")
        }

        for req in ["__TEXT", "__PRELINK_TEXT", "__TEXT_EXEC", "__PRELINK_INFO", "__DATA", "__LINKEDIT"] {
            guard segByName[req] != nil else {
                throw MachOBootError.invalidMachO("Missing required outer segment '\(req)'.")
            }
        }

        let vaBase = segByName["__TEXT"]!.vmaddr
        guard (vaBase % pageSize) == 0 else {
            throw MachOBootError.invalidMachO("vaBase is not 16 KiB aligned.")
        }

        var prevEnd: UInt64 = 0
        for seg in outer.segments {
            guard (seg.fileoff % pageSize) == 0, (seg.filesize % pageSize) == 0 else {
                throw MachOBootError.invalidMachO("Segment '\(seg.name)' is not 16 KiB aligned.")
            }
            guard seg.vmsize == seg.filesize else {
                throw MachOBootError.invalidMachO("Segment '\(seg.name)' is not fully file-backed.")
            }
            guard seg.vmaddr >= vaBase, (seg.vmaddr - vaBase) == seg.fileoff else {
                throw MachOBootError.invalidMachO("Segment '\(seg.name)' violates fileoff == vmaddr - vaBase.")
            }
            guard seg.fileoff >= prevEnd else {
                throw MachOBootError.invalidMachO("Segment '\(seg.name)' overlaps previous segment.")
            }
            guard seg.fileoff + seg.filesize <= logicalSize else {
                throw MachOBootError.invalidMachO("Segment '\(seg.name)' extends past EOF.")
            }
            prevEnd = seg.fileoff + seg.filesize
        }

        let textExec = segByName["__TEXT_EXEC"]!
        guard textExec.initprot == vmProtRX, textExec.maxprot == vmProtRX else {
            throw MachOBootError.invalidMachO("__TEXT_EXEC must have RX permissions (0x5).")
        }
        guard let teSec = outer.sections["__TEXT_EXEC,__text"],
              teSec.addr == textExec.vmaddr,
              UInt64(teSec.offset) == textExec.fileoff,
              teSec.size == textExec.vmsize,
              (teSec.flags & textExecSectionFlags) == textExecSectionFlags
        else {
            throw MachOBootError.invalidMachO("Outer __TEXT_EXEC,__text section is invalid.")
        }

        guard let entryPC = outer.entryPC, let x16 = outer.x16 else {
            throw MachOBootError.invalidMachO("Missing outer LC_UNIXTHREAD.")
        }
        guard entryPC >= textExec.vmaddr && entryPC < textExec.vmaddr + textExec.vmsize else {
            throw MachOBootError.invalidMachO("Entry PC falls outside __TEXT_EXEC.")
        }
        guard x16 == textExec.vmaddr else {
            throw MachOBootError.invalidMachO("LC_UNIXTHREAD x16 does not match __TEXT_EXEC vmaddr.")
        }

        guard let outerUUID = outer.uuid else {
            throw MachOBootError.invalidMachO("Missing outer LC_UUID.")
        }

        let prelinkSeg = segByName["__PRELINK_INFO"]!
        guard let piSec = outer.sections["__PRELINK_INFO,__info"],
              UInt64(piSec.offset) >= prelinkSeg.fileoff,
              UInt64(piSec.offset) + piSec.size <= prelinkSeg.fileoff + prelinkSeg.filesize
        else {
            throw MachOBootError.invalidMachO("Invalid __PRELINK_INFO,__info section.")
        }

        let plistData = try readRange(UInt64(piSec.offset), Int(piSec.size))
        let trimmedPlistData: Data
        if let zeroIdx = plistData.firstIndex(of: 0) {
            trimmedPlistData = plistData[..<zeroIdx]
        } else {
            trimmedPlistData = plistData
        }
        let plistObj = try PropertyListSerialization.propertyList(
            from: trimmedPlistData,
            options: [],
            format: nil
        )
        guard let plistDict = plistObj as? [String: Any],
              plistDict["_PrelinkInfoDictionary"] != nil,
              let kcidData = plistDict["_PrelinkKCID"] as? Data
        else {
            throw MachOBootError.invalidMachO("__PRELINK_INFO plist missing required keys.")
        }
        let kcidMatches = Array(kcidData) == outerUUID
        guard kcidMatches else {
            throw MachOBootError.invalidMachO("_PrelinkKCID does not match outer LC_UUID.")
        }

        guard let fixups = outer.fixups else {
            throw MachOBootError.invalidMachO("Missing LC_DYLD_CHAINED_FIXUPS.")
        }
        let linkeditSeg = segByName["__LINKEDIT"]!
        guard UInt64(fixups.dataoff) >= linkeditSeg.fileoff,
              UInt64(fixups.dataoff) + UInt64(fixups.datasize) <= linkeditSeg.fileoff + linkeditSeg.filesize,
              fixups.datasize >= 32
        else {
            throw MachOBootError.invalidMachO("LC_DYLD_CHAINED_FIXUPS outside __LINKEDIT.")
        }

        let fixupsBytes = [UInt8](try readRange(UInt64(fixups.dataoff), Int(fixups.datasize)))
        let fixupsVer = readUInt32LE(fixupsBytes, at: 0)
        let startsOff = Int(readUInt32LE(fixupsBytes, at: 4))
        let importsOff = Int(readUInt32LE(fixupsBytes, at: 8))
        let symbolsOff = Int(readUInt32LE(fixupsBytes, at: 12))
        let importsCount = readUInt32LE(fixupsBytes, at: 16)
        guard fixupsVer == 0,
              importsCount == 0,
              startsOff + 4 <= fixupsBytes.count,
              importsOff <= fixupsBytes.count,
              symbolsOff <= fixupsBytes.count
        else {
            throw MachOBootError.invalidMachO("Invalid dyld_chained_fixups_header.")
        }
        let segCount = Int(readUInt32LE(fixupsBytes, at: startsOff))
        guard segCount == outer.segments.count,
              startsOff + 4 + segCount * 4 <= fixupsBytes.count
        else {
            throw MachOBootError.invalidMachO("Chained fixups seg_count mismatch.")
        }
        for i in 0..<segCount {
            if readUInt32LE(fixupsBytes, at: startsOff + 4 + i * 4) != 0 {
                throw MachOBootError.invalidMachO("Expected empty chained fixups (zero starts).")
            }
        }

        guard let kernelEntry = outer.filesetEntries[kernelEntryID] else {
            throw MachOBootError.invalidMachO("Missing LC_FILESET_ENTRY for com.apple.kernel.")
        }
        guard kernelEntry.vmaddr - vaBase == kernelEntry.fileoff,
              kernelEntry.fileoff < textExecFileOffset
        else {
            throw MachOBootError.invalidMachO("Invalid com.apple.kernel LC_FILESET_ENTRY offsets.")
        }

        let inner = try parseMachOSlice(
            headerBytes,
            headerOffset: Int(kernelEntry.fileoff),
            expectedFiletype: mhExecute
        )
        guard let kernelUUID = inner.uuid else {
            throw MachOBootError.invalidMachO("Inner com.apple.kernel missing LC_UUID.")
        }
        let ksegByName = Dictionary(uniqueKeysWithValues: inner.segments.map { ($0.name, $0) })
        if ksegByName["__TEXT_BOOT_EXEC"] != nil {
            throw MachOBootError.forbiddenSegmentPresent("__TEXT_BOOT_EXEC")
        }
        for req in ["__TEXT_EXEC", "__DATA", "__LINKEDIT"] {
            guard let innerSeg = ksegByName[req],
                  let outerSeg = segByName[req],
                  innerSeg.vmaddr == outerSeg.vmaddr,
                  innerSeg.vmsize == outerSeg.vmsize,
                  innerSeg.fileoff == outerSeg.fileoff,
                  innerSeg.filesize == outerSeg.filesize
            else {
                throw MachOBootError.invalidMachO("Inner com.apple.kernel segment '\(req)' diverges from outer.")
            }
        }
        guard let kTeSec = inner.sections["__TEXT_EXEC,__text"],
              kTeSec.addr == textExec.vmaddr,
              UInt64(kTeSec.offset) == textExec.fileoff,
              kTeSec.size == textExec.vmsize
        else {
            throw MachOBootError.invalidMachO("Inner com.apple.kernel __TEXT_EXEC,__text section diverges.")
        }

        return MachOLayoutValidation(
            logicalSize: logicalSize,
            vaBase: vaBase,
            entryPC: entryPC,
            x16: x16,
            expectedKcev: x16 - vaBase,
            textExecVMAddr: textExec.vmaddr,
            textExecFileOff: textExec.fileoff,
            textExecSize: textExec.vmsize,
            hasTextBootExec: false,
            hasDataSptm: false,
            outerUUID: formatUUID(outerUUID),
            kernelUUID: formatUUID(kernelUUID),
            prelinkKCIDMatches: kcidMatches,
            fixupsDataOff: fixups.dataoff,
            fixupsDataSize: fixups.datasize,
            outerSegments: outer.segments,
            kernelSegments: inner.segments
        )
    }

    // MARK: POSIX pwrite / pread Helpers

    private static func pwriteAll(fd: Int32, data: Data, offset: off_t) throws {
        guard !data.isEmpty else { return }
        try data.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return }
            var written = 0
            let total = data.count
            while written < total {
                let res = Darwin.pwrite(fd, base.advanced(by: written), total - written, offset + off_t(written))
                if res < 0 {
                    if errno == EINTR { continue }
                    throw MachOBootError.sparseIOError(
                        operation: "pwrite",
                        errnoCode: errno,
                        detail: String(cString: strerror(errno))
                    )
                }
                if res == 0 {
                    throw MachOBootError.sparseIOError(
                        operation: "pwrite",
                        errnoCode: EIO,
                        detail: "pwrite returned 0 bytes"
                    )
                }
                written += res
            }
        }
    }

    private static func preadExact(fd: Int32, length: Int, offset: off_t) throws -> Data {
        guard length > 0 else { return Data() }
        var out = Data(count: length)
        try out.withUnsafeMutableBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return }
            var totalRead = 0
            while totalRead < length {
                let res = Darwin.pread(fd, base.advanced(by: totalRead), length - totalRead, offset + off_t(totalRead))
                if res < 0 {
                    if errno == EINTR { continue }
                    throw MachOBootError.sparseIOError(
                        operation: "pread",
                        errnoCode: errno,
                        detail: String(cString: strerror(errno))
                    )
                }
                if res == 0 {
                    throw MachOBootError.readbackMismatch(
                        "Unexpected EOF during pread at offset \(offset + off_t(totalRead))."
                    )
                }
                totalRead += res
            }
        }
        return out
    }
}
