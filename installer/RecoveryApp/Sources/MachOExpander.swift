// MachOExpander.swift - Pure Swift 64-bit Mach-O sparse __TEXT_EXEC expander & kmutil boot properties parser.
// SPDX-License-Identifier: MIT

import Darwin
import Foundation

struct MachOExpansionReport {
    let inputPath: String
    let outputPath: String
    let oldTextExecVmSize: UInt64
    let oldTextExecFileSize: UInt64
    let newTextExecSize: UInt64
    let deltaFileBytes: UInt64
    let deltaVmBytes: UInt64
    let outputLogicalBytes: UInt64
    let outputPhysicalBytes: UInt64
    let wasAlreadyExpanded: Bool
}

struct MachOBootProperties {
    let values: [String: UInt64]

    var kcbz: UInt64? { values["kcbz"] }
    var kcrz: UInt64? { values["kcrz"] }
    var kclo: UInt64? { values["kclo"] }
    var kcep: UInt64? { values["kcep"] }

    /// Parse `kmutil inspect -z -B <path> --show-mach-boot-properties` stdout.
    static func parse(fromKmutilOutput output: String) -> MachOBootProperties? {
        var parsed: [String: UInt64] = [:]
        var insideBraces = false

        for rawLine in output.split(whereSeparator: \.isNewline) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if line == "{" {
                insideBraces = true
                continue
            }
            if line == "}" {
                if insideBraces && !parsed.isEmpty {
                    break
                }
                insideBraces = false
                continue
            }
            guard insideBraces else { continue }
            let parts = line.split(separator: ":", maxSplits: 1)
            guard parts.count == 2 else { continue }
            let key = parts[0].trimmingCharacters(in: .whitespacesAndNewlines)
            let valStr = parts[1].trimmingCharacters(in: .whitespacesAndNewlines)
            if valStr.hasPrefix("0x") || valStr.hasPrefix("0X") {
                if let v = UInt64(valStr.dropFirst(2), radix: 16) {
                    parsed[key] = v
                }
            } else if let v = UInt64(valStr, radix: 10) {
                parsed[key] = v
            }
        }

        return parsed.isEmpty ? nil : MachOBootProperties(values: parsed)
    }
}

enum MachOExpander {
    static let pageSize: UInt64 = 16_384               // 16 KiB Apple Silicon page
    static let twoMiB: UInt64 = 2 * 1024 * 1024        // 2 MiB L2 block alignment
    static let mib: UInt64 = 1024 * 1024

    // Mach-O 64-bit constants (little-endian ARM64)
    private static let mhMagic64: UInt32 = 0xfeedfacf
    private static let cpuTypeARM64: UInt32 = 0x0100000c
    private static let lcSymtab: UInt32 = 0x00000002
    private static let lcUnixThread: UInt32 = 0x00000005
    private static let lcDysymtab: UInt32 = 0x0000000b
    private static let lcSegment64: UInt32 = 0x00000019
    private static let lcCodeSignature: UInt32 = 0x0000001d
    private static let lcSegmentSplitInfo: UInt32 = 0x0000001e
    private static let lcFunctionStarts: UInt32 = 0x00000026
    private static let lcDataInCode: UInt32 = 0x00000029
    private static let lcMain: UInt32 = 0x80000028
    private static let lcDyldExportsTrie: UInt32 = 0x80000033
    private static let lcDyldChainedFixups: UInt32 = 0x80000034
    private static let lcFilesetEntry: UInt32 = 0x80000035
    private static let armThreadState64Flavor: UInt32 = 6

    private static let machHeader64Size = 32
    private static let segmentCommand64Size = 72
    private static let section64Size = 80
    private static let copyChunkSize = 1024 * 1024

    /// Target `__TEXT_EXEC` size: `slot + (2 MiB - 16 KiB) + window`.
    static func targetTextExecSize(stage1SlotMiB: Int, executeWindowMiB: Int) -> UInt64 {
        let slotBytes = UInt64(max(1, stage1SlotMiB)) * mib
        let padBytes = twoMiB - pageSize
        let windowBytes = UInt64(max(1, executeWindowMiB)) * mib
        return slotBytes + padBytes + windowBytes
    }

    /// Expand `__TEXT_EXEC` sparsely in a 64-bit ARM64 Mach-O so APFS allocates ZERO blocks for the zero-fill window.
    /// Safe when `inputURL == outputURL` (writes to sibling temp file and atomically renames).
    static func expandSparse(
        inputURL: URL,
        outputURL: URL,
        stage1SlotMiB: Int,
        executeWindowMiB: Int
    ) throws -> MachOExpansionReport {
        let inPath = inputURL.path
        let outPath = outputURL.path

        var inStat = stat()
        guard stat(inPath, &inStat) == 0 else {
            throw RecoveryError.machOExpansionFailed(detail: "Cannot stat input Mach-O: \(inPath)")
        }
        guard (inStat.st_mode & S_IFMT) == S_IFREG else {
            throw RecoveryError.machOExpansionFailed(detail: "Input Mach-O is not a regular file: \(inPath)")
        }
        let inputFileSize = UInt64(inStat.st_size)
        guard inputFileSize >= UInt64(machHeader64Size) else {
            throw RecoveryError.machOExpansionFailed(detail: "Input file too small (\(inputFileSize) bytes).")
        }

        let inFD = open(inPath, O_RDONLY)
        guard inFD >= 0 else {
            throw RecoveryError.machOExpansionFailed(detail: "open(\(inPath)) failed: \(String(cString: strerror(errno)))")
        }
        defer { close(inFD) }

        // Read Mach-O 64-bit header (32 bytes)
        var headerBytes = [UInt8](repeating: 0, count: machHeader64Size)
        try preadExact(fd: inFD, into: &headerBytes, count: machHeader64Size, offset: 0)

        let magic = readUInt32(headerBytes, at: 0)
        guard magic == mhMagic64 else {
            throw RecoveryError.machOExpansionFailed(
                detail: String(format: "Not a 64-bit little-endian Mach-O (magic=0x%08x).", magic)
            )
        }
        let cpuType = readUInt32(headerBytes, at: 4)
        guard cpuType == cpuTypeARM64 else {
            throw RecoveryError.machOExpansionFailed(
                detail: String(format: "Expected ARM64 Mach-O (cputype=0x%08x).", cpuType)
            )
        }
        let ncmds = Int(readUInt32(headerBytes, at: 16))
        let sizeofcmds = Int(readUInt32(headerBytes, at: 20))
        guard ncmds > 0, sizeofcmds > 0 else {
            throw RecoveryError.machOExpansionFailed(detail: "Mach-O has empty load command table.")
        }
        let headerAndCmdsLen = machHeader64Size + sizeofcmds
        guard UInt64(headerAndCmdsLen) <= inputFileSize, headerAndCmdsLen <= 4 * 1024 * 1024 else {
            throw RecoveryError.machOExpansionFailed(
                detail: "Mach-O load commands exceed file bounds (sizeofcmds=\(sizeofcmds), fileSize=\(inputFileSize))."
            )
        }

        // Load full header + load commands buffer for mutation
        var metaBuf = [UInt8](repeating: 0, count: headerAndCmdsLen)
        try preadExact(fd: inFD, into: &metaBuf, count: headerAndCmdsLen, offset: 0)

        // First pass: locate __TEXT_EXEC and validate segment layout
        var textExecCmdOffset: Int?
        var oldVmAddr: UInt64 = 0
        var oldVmSize: UInt64 = 0
        var oldFileOff: UInt64 = 0
        var oldFileSize: UInt64 = 0

        var segments: [(offset: Int, name: String, vmaddr: UInt64, vmsize: UInt64, fileoff: UInt64, filesize: UInt64, nsects: Int)] = []

        var cursor = machHeader64Size
        for idx in 0..<ncmds {
            guard cursor + 8 <= headerAndCmdsLen else {
                throw RecoveryError.machOExpansionFailed(detail: "Truncated load command #\(idx).")
            }
            let cmd = readUInt32(metaBuf, at: cursor)
            let cmdsize = Int(readUInt32(metaBuf, at: cursor + 4))
            guard cmdsize >= 8, cursor + cmdsize <= headerAndCmdsLen else {
                throw RecoveryError.machOExpansionFailed(detail: "Invalid cmdsize \(cmdsize) at load command #\(idx).")
            }
            if cmd == lcSegment64 {
                guard cmdsize >= segmentCommand64Size else {
                    throw RecoveryError.machOExpansionFailed(detail: "Truncated LC_SEGMENT_64 at #\(idx).")
                }
                let name = readFixedCString(metaBuf, at: cursor + 8, maxLen: 16)
                let vmaddr = readUInt64(metaBuf, at: cursor + 24)
                let vmsize = readUInt64(metaBuf, at: cursor + 32)
                let fileoff = readUInt64(metaBuf, at: cursor + 40)
                let filesize = readUInt64(metaBuf, at: cursor + 48)
                let nsects = Int(readUInt32(metaBuf, at: cursor + 64))
                guard segmentCommand64Size + nsects * section64Size <= cmdsize else {
                    throw RecoveryError.machOExpansionFailed(detail: "Sections overflow LC_SEGMENT_64 '\(name)'.")
                }
                segments.append((cursor, name, vmaddr, vmsize, fileoff, filesize, nsects))
                if name == "__TEXT_EXEC" {
                    textExecCmdOffset = cursor
                    oldVmAddr = vmaddr
                    oldVmSize = vmsize
                    oldFileOff = fileoff
                    oldFileSize = filesize
                }
            }
            cursor += cmdsize
        }

        guard let teOffset = textExecCmdOffset else {
            throw RecoveryError.machOExpansionFailed(detail: "Mach-O does not contain a __TEXT_EXEC segment.")
        }

        guard oldFileOff + oldFileSize <= inputFileSize else {
            throw RecoveryError.machOExpansionFailed(
                detail: "__TEXT_EXEC file range [\(oldFileOff)..\(oldFileOff + oldFileSize)) exceeds file size \(inputFileSize)."
            )
        }

        let requestedSize = targetTextExecSize(stage1SlotMiB: stage1SlotMiB, executeWindowMiB: executeWindowMiB)
        let alignedTarget = alignUp(max(requestedSize, max(oldVmSize, oldFileSize)), to: pageSize)

        // Idempotent path: already expanded to >= requested size and file-backed
        if oldVmSize >= requestedSize && oldFileSize >= requestedSize && oldVmSize == oldFileSize {
            if inputURL.standardizedFileURL == outputURL.standardizedFileURL {
                let phys = UInt64(inStat.st_blocks) * 512
                return MachOExpansionReport(
                    inputPath: inPath,
                    outputPath: outPath,
                    oldTextExecVmSize: oldVmSize,
                    oldTextExecFileSize: oldFileSize,
                    newTextExecSize: oldFileSize,
                    deltaFileBytes: 0,
                    deltaVmBytes: 0,
                    outputLogicalBytes: inputFileSize,
                    outputPhysicalBytes: phys,
                    wasAlreadyExpanded: true
                )
            }
            // Copy sparsely/verbatim to outputURL
            try copyFileAtomically(fromFD: inFD, fileSize: inputFileSize, to: outputURL)
            var outStat = stat()
            _ = stat(outPath, &outStat)
            return MachOExpansionReport(
                inputPath: inPath,
                outputPath: outPath,
                oldTextExecVmSize: oldVmSize,
                oldTextExecFileSize: oldFileSize,
                newTextExecSize: oldFileSize,
                deltaFileBytes: 0,
                deltaVmBytes: 0,
                outputLogicalBytes: inputFileSize,
                outputPhysicalBytes: UInt64(outStat.st_blocks) * 512,
                wasAlreadyExpanded: true
            )
        }

        let oldTextExecFileEnd = oldFileOff + oldFileSize
        let oldTextExecVmEnd = oldVmAddr + oldVmSize
        let deltaFile = alignedTarget - oldFileSize
        let deltaVM = alignedTarget - oldVmSize

        // Verify no other segment overlaps the interior of __TEXT_EXEC
        for seg in segments where seg.offset != teOffset {
            let segFileEnd = seg.fileoff + seg.filesize
            if seg.filesize > 0 && seg.fileoff < oldTextExecFileEnd && segFileEnd > oldFileOff {
                throw RecoveryError.machOExpansionFailed(
                    detail: "Segment '\(seg.name)' overlaps __TEXT_EXEC file range."
                )
            }
            let segVmEnd = seg.vmaddr + seg.vmsize
            if seg.vmsize > 0 && seg.vmaddr < oldTextExecVmEnd && segVmEnd > oldVmAddr {
                throw RecoveryError.machOExpansionFailed(
                    detail: "Segment '\(seg.name)' overlaps __TEXT_EXEC VM range."
                )
            }
        }

        // Second pass: update load commands in metaBuf
        cursor = machHeader64Size
        for _ in 0..<ncmds {
            let cmd = readUInt32(metaBuf, at: cursor)
            let cmdsize = Int(readUInt32(metaBuf, at: cursor + 4))

            switch cmd {
            case lcSegment64:
                if cursor == teOffset {
                    writeUInt64(&metaBuf, at: cursor + 32, value: alignedTarget) // vmsize
                    writeUInt64(&metaBuf, at: cursor + 48, value: alignedTarget) // filesize
                } else {
                    let vmaddr = readUInt64(metaBuf, at: cursor + 24)
                    let fileoff = readUInt64(metaBuf, at: cursor + 40)
                    let nsects = Int(readUInt32(metaBuf, at: cursor + 64))

                    if vmaddr >= oldTextExecVmEnd {
                        writeUInt64(&metaBuf, at: cursor + 24, value: vmaddr &+ deltaVM)
                    }
                    if fileoff >= oldTextExecFileEnd && (fileoff > 0 || oldTextExecFileEnd == 0) {
                        writeUInt64(&metaBuf, at: cursor + 40, value: fileoff + deltaFile)
                    }

                    for sIdx in 0..<nsects {
                        let sOff = cursor + segmentCommand64Size + sIdx * section64Size
                        let sAddr = readUInt64(metaBuf, at: sOff + 32)
                        let sFileOff = readUInt32(metaBuf, at: sOff + 48)
                        let sRelOff = readUInt32(metaBuf, at: sOff + 56)

                        if sAddr >= oldTextExecVmEnd {
                            writeUInt64(&metaBuf, at: sOff + 32, value: sAddr &+ deltaVM)
                        }
                        if sFileOff != 0 && UInt64(sFileOff) >= oldTextExecFileEnd {
                            let shifted = UInt64(sFileOff) + deltaFile
                            guard shifted <= UInt64(UInt32.max) else {
                                throw RecoveryError.machOExpansionFailed(detail: "Section file offset overflow.")
                            }
                            writeUInt32(&metaBuf, at: sOff + 48, value: UInt32(shifted))
                        }
                        if sRelOff != 0 && UInt64(sRelOff) >= oldTextExecFileEnd {
                            let shifted = UInt64(sRelOff) + deltaFile
                            guard shifted <= UInt64(UInt32.max) else {
                                throw RecoveryError.machOExpansionFailed(detail: "Section reloff overflow.")
                            }
                            writeUInt32(&metaBuf, at: sOff + 56, value: UInt32(shifted))
                        }
                    }
                }

            case lcFilesetEntry:
                if cmdsize >= 24 {
                    let vmaddr = readUInt64(metaBuf, at: cursor + 8)
                    let fileoff = readUInt64(metaBuf, at: cursor + 16)
                    if vmaddr >= oldTextExecVmEnd {
                        writeUInt64(&metaBuf, at: cursor + 8, value: vmaddr &+ deltaVM)
                    }
                    if fileoff >= oldTextExecFileEnd {
                        writeUInt64(&metaBuf, at: cursor + 16, value: fileoff + deltaFile)
                    }
                }

            case lcSymtab:
                if cmdsize >= 24 {
                    try shiftUInt32OffsetIfNeeded(&metaBuf, at: cursor + 8, threshold: oldTextExecFileEnd, delta: deltaFile)
                    try shiftUInt32OffsetIfNeeded(&metaBuf, at: cursor + 16, threshold: oldTextExecFileEnd, delta: deltaFile)
                }

            case lcDysymtab:
                if cmdsize >= 80 {
                    for fieldOffset in [32, 40, 48, 56, 64, 72] {
                        try shiftUInt32OffsetIfNeeded(&metaBuf, at: cursor + fieldOffset, threshold: oldTextExecFileEnd, delta: deltaFile)
                    }
                }

            case lcCodeSignature, lcSegmentSplitInfo, lcFunctionStarts, lcDataInCode, lcDyldExportsTrie, lcDyldChainedFixups:
                if cmdsize >= 16 {
                    try shiftUInt32OffsetIfNeeded(&metaBuf, at: cursor + 8, threshold: oldTextExecFileEnd, delta: deltaFile)
                }

            case lcMain:
                if cmdsize >= 16 {
                    let entryOff = readUInt64(metaBuf, at: cursor + 8)
                    if entryOff >= oldTextExecFileEnd {
                        writeUInt64(&metaBuf, at: cursor + 8, value: entryOff + deltaFile)
                    }
                }

            case lcUnixThread:
                if cmdsize >= 280 {
                    let flavor = readUInt32(metaBuf, at: cursor + 8)
                    if flavor == armThreadState64Flavor {
                        let pcOffset = cursor + 16 + 32 * 8 // x0..x28, fp, lr, sp (32*8), then pc
                        let pc = readUInt64(metaBuf, at: pcOffset)
                        if pc >= oldTextExecVmEnd {
                            writeUInt64(&metaBuf, at: pcOffset, value: pc &+ deltaVM)
                        }
                    }
                }

            default:
                break
            }

            cursor += cmdsize
        }

        // Write sparse output atomically via temp file in same directory
        let parentDir = outputURL.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: parentDir, withIntermediateDirectories: true)
        let tmpPath = outPath + ".expanding.\(getpid())"
        unlink(tmpPath)

        let outFD = open(tmpPath, O_CREAT | O_TRUNC | O_WRONLY, 0o644)
        guard outFD >= 0 else {
            throw RecoveryError.machOExpansionFailed(detail: "Cannot create temp output \(tmpPath): \(String(cString: strerror(errno)))")
        }

        var succeeded = false
        defer {
            close(outFD)
            if !succeeded {
                unlink(tmpPath)
            }
        }

        // 1. Write updated Mach-O header + load commands at offset 0
        try pwriteExact(fd: outFD, from: metaBuf, count: headerAndCmdsLen, offset: 0)

        // 2. Copy pre-hole bytes [headerAndCmdsLen ..< oldTextExecFileEnd]
        if oldTextExecFileEnd > UInt64(headerAndCmdsLen) {
            try copyRange(
                fromFD: inFD,
                toFD: outFD,
                srcOffset: UInt64(headerAndCmdsLen),
                dstOffset: UInt64(headerAndCmdsLen),
                length: oldTextExecFileEnd - UInt64(headerAndCmdsLen)
            )
        }

        // 3. Skip [oldTextExecFileEnd ..< oldTextExecFileEnd + deltaFile] as an APFS sparse hole!
        // 4. Copy trailing bytes [oldTextExecFileEnd ..< inputFileSize] shifted by deltaFile
        let finalLogicalSize = inputFileSize + deltaFile
        if inputFileSize > oldTextExecFileEnd {
            try copyRange(
                fromFD: inFD,
                toFD: outFD,
                srcOffset: oldTextExecFileEnd,
                dstOffset: oldTextExecFileEnd + deltaFile,
                length: inputFileSize - oldTextExecFileEnd
            )
        }

        // 5. Ensure final logical file size (handles case where __TEXT_EXEC is the last segment)
        guard ftruncate(outFD, off_t(finalLogicalSize)) == 0 else {
            throw RecoveryError.machOExpansionFailed(detail: "ftruncate failed: \(String(cString: strerror(errno)))")
        }
        _ = fsync(outFD)

        guard rename(tmpPath, outPath) == 0 else {
            throw RecoveryError.machOExpansionFailed(detail: "Atomic rename to \(outPath) failed: \(String(cString: strerror(errno)))")
        }
        succeeded = true

        var outStat = stat()
        _ = stat(outPath, &outStat)
        return MachOExpansionReport(
            inputPath: inPath,
            outputPath: outPath,
            oldTextExecVmSize: oldVmSize,
            oldTextExecFileSize: oldFileSize,
            newTextExecSize: alignedTarget,
            deltaFileBytes: deltaFile,
            deltaVmBytes: deltaVM,
            outputLogicalBytes: finalLogicalSize,
            outputPhysicalBytes: UInt64(outStat.st_blocks) * 512,
            wasAlreadyExpanded: false
        )
    }

    // MARK: - Helpers

    private static func alignUp(_ value: UInt64, to alignment: UInt64) -> UInt64 {
        let mask = alignment - 1
        return (value + mask) & ~mask
    }

    private static func readUInt32(_ buf: [UInt8], at offset: Int) -> UInt32 {
        UInt32(buf[offset])
            | (UInt32(buf[offset + 1]) << 8)
            | (UInt32(buf[offset + 2]) << 16)
            | (UInt32(buf[offset + 3]) << 24)
    }

    private static func readUInt64(_ buf: [UInt8], at offset: Int) -> UInt64 {
        let lo = UInt64(readUInt32(buf, at: offset))
        let hi = UInt64(readUInt32(buf, at: offset + 4))
        return lo | (hi << 32)
    }

    private static func writeUInt32(_ buf: inout [UInt8], at offset: Int, value: UInt32) {
        buf[offset] = UInt8(value & 0xff)
        buf[offset + 1] = UInt8((value >> 8) & 0xff)
        buf[offset + 2] = UInt8((value >> 16) & 0xff)
        buf[offset + 3] = UInt8((value >> 24) & 0xff)
    }

    private static func writeUInt64(_ buf: inout [UInt8], at offset: Int, value: UInt64) {
        writeUInt32(&buf, at: offset, value: UInt32(value & 0xffff_ffff))
        writeUInt32(&buf, at: offset + 4, value: UInt32((value >> 32) & 0xffff_ffff))
    }

    private static func readFixedCString(_ buf: [UInt8], at offset: Int, maxLen: Int) -> String {
        var bytes: [UInt8] = []
        bytes.reserveCapacity(maxLen)
        for i in 0..<maxLen {
            let b = buf[offset + i]
            if b == 0 { break }
            bytes.append(b)
        }
        return String(bytes: bytes, encoding: .ascii) ?? ""
    }

    private static func shiftUInt32OffsetIfNeeded(
        _ buf: inout [UInt8],
        at offset: Int,
        threshold: UInt64,
        delta: UInt64
    ) throws {
        let current = readUInt32(buf, at: offset)
        if current != 0 && UInt64(current) >= threshold {
            let shifted = UInt64(current) + delta
            guard shifted <= UInt64(UInt32.max) else {
                throw RecoveryError.machOExpansionFailed(detail: "Load command 32-bit file offset overflow.")
            }
            writeUInt32(&buf, at: offset, value: UInt32(shifted))
        }
    }

    private static func preadExact(fd: Int32, into buf: inout [UInt8], count: Int, offset: UInt64) throws {
        var done = 0
        try buf.withUnsafeMutableBytes { raw in
            guard let base = raw.baseAddress else { return }
            while done < count {
                let n = pread(fd, base.advanced(by: done), count - done, off_t(offset + UInt64(done)))
                if n > 0 {
                    done += n
                } else if n == 0 {
                    throw RecoveryError.machOExpansionFailed(detail: "Unexpected EOF reading Mach-O at offset \(offset + UInt64(done)).")
                } else if errno != EINTR {
                    throw RecoveryError.machOExpansionFailed(detail: "pread failed: \(String(cString: strerror(errno)))")
                }
            }
        }
    }

    private static func pwriteExact(fd: Int32, from buf: [UInt8], count: Int, offset: UInt64) throws {
        var done = 0
        try buf.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            while done < count {
                let n = pwrite(fd, base.advanced(by: done), count - done, off_t(offset + UInt64(done)))
                if n > 0 {
                    done += n
                } else if n < 0 && errno == EINTR {
                    continue
                } else {
                    throw RecoveryError.machOExpansionFailed(detail: "pwrite failed: \(String(cString: strerror(errno)))")
                }
            }
        }
    }

    private static func copyRange(
        fromFD: Int32,
        toFD: Int32,
        srcOffset: UInt64,
        dstOffset: UInt64,
        length: UInt64
    ) throws {
        var chunk = [UInt8](repeating: 0, count: min(copyChunkSize, Int(min(length, UInt64(copyChunkSize)))))
        var remaining = length
        var curSrc = srcOffset
        var curDst = dstOffset

        while remaining > 0 {
            let step = Int(min(remaining, UInt64(chunk.count)))
            try preadExact(fd: fromFD, into: &chunk, count: step, offset: curSrc)
            // Preserve sparse holes when copying already-sparse regions (only write non-zero chunks).
            if chunk[0..<step].contains(where: { $0 != 0 }) {
                try pwriteExact(fd: toFD, from: chunk, count: step, offset: curDst)
            }
            curSrc += UInt64(step)
            curDst += UInt64(step)
            remaining -= UInt64(step)
        }
    }

    private static func copyFileAtomically(fromFD: Int32, fileSize: UInt64, to outputURL: URL) throws {
        let parentDir = outputURL.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: parentDir, withIntermediateDirectories: true)
        let tmpPath = outputURL.path + ".copy.\(getpid())"
        unlink(tmpPath)

        let outFD = open(tmpPath, O_CREAT | O_TRUNC | O_WRONLY, 0o644)
        guard outFD >= 0 else {
            throw RecoveryError.machOExpansionFailed(detail: "Cannot create \(tmpPath): \(String(cString: strerror(errno)))")
        }
        var succeeded = false
        defer {
            close(outFD)
            if !succeeded { unlink(tmpPath) }
        }
        if fileSize > 0 {
            try copyRange(fromFD: fromFD, toFD: outFD, srcOffset: 0, dstOffset: 0, length: fileSize)
        }
        guard ftruncate(outFD, off_t(fileSize)) == 0 else {
            throw RecoveryError.machOExpansionFailed(detail: "ftruncate failed: \(String(cString: strerror(errno)))")
        }
        _ = fsync(outFD)
        guard rename(tmpPath, outputURL.path) == 0 else {
            throw RecoveryError.machOExpansionFailed(detail: "rename failed: \(String(cString: strerror(errno)))")
        }
        succeeded = true
    }
}
