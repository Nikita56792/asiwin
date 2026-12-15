import Foundation

public struct TraceBundleSnapshot: Codable, Sendable {
    public let exportedAt: Date
    public let hardware: HardwareSnapshot?
    public let assets: AssetInventory?
    public let selectedImage: WindowsImageInfo?
    public let options: InstallOptions
    public let partitionPlan: PartitionPlan?
    public let preflightChecks: [PreflightCheckResult]
    public let plannedCommands: [PlannedCommand]
    public let stageStates: [StageProgressState]
    public let recoveryBootCommand: String
    public let rollbackGuidance: [String]
    public let entries: [TraceEntry]

    public init(
        exportedAt: Date = Date(),
        hardware: HardwareSnapshot? = nil,
        assets: AssetInventory? = nil,
        selectedImage: WindowsImageInfo? = nil,
        options: InstallOptions = InstallOptions(),
        partitionPlan: PartitionPlan? = nil,
        preflightChecks: [PreflightCheckResult] = [],
        plannedCommands: [PlannedCommand] = [],
        stageStates: [StageProgressState] = [],
        recoveryBootCommand: String = "",
        rollbackGuidance: [String] = [],
        entries: [TraceEntry] = []
    ) {
        self.exportedAt = exportedAt
        self.hardware = hardware
        self.assets = assets
        self.selectedImage = selectedImage
        self.options = options
        self.partitionPlan = partitionPlan
        self.preflightChecks = preflightChecks
        self.plannedCommands = plannedCommands
        self.stageStates = stageStates
        self.recoveryBootCommand = recoveryBootCommand
        self.rollbackGuidance = rollbackGuidance
        self.entries = entries
    }
}

public final class TraceLogger: @unchecked Sendable {
    private let lock = NSLock()
    private var startUptimeNs: UInt64
    private var entries: [TraceEntry] = []
    private let maxEntries: Int
    private var onEntryCallback: (@Sendable (TraceEntry) -> Void)?

    public init(maxEntries: Int = 5_000, onEntry: (@Sendable (TraceEntry) -> Void)? = nil) {
        self.startUptimeNs = DispatchTime.now().uptimeNanoseconds
        self.maxEntries = max(100, maxEntries)
        self.onEntryCallback = onEntry
    }

    public func setOnEntry(_ callback: (@Sendable (TraceEntry) -> Void)?) {
        lock.lock()
        onEntryCallback = callback
        lock.unlock()
    }

    public func resetClock() {
        lock.lock()
        startUptimeNs = DispatchTime.now().uptimeNanoseconds
        lock.unlock()
    }

    public func clear() {
        lock.lock()
        entries.removeAll(keepingCapacity: true)
        startUptimeNs = DispatchTime.now().uptimeNanoseconds
        lock.unlock()
    }

    public var count: Int {
        lock.lock()
        defer { lock.unlock() }
        return entries.count
    }

    @discardableResult
    public func log(
        level: TraceLevel,
        stage: PipelineStage,
        message: String,
        command: String? = nil,
        exitCode: Int32? = nil
    ) -> TraceEntry {
        let nowNs = DispatchTime.now().uptimeNanoseconds
        lock.lock()
        let deltaNs = nowNs >= startUptimeNs ? (nowNs - startUptimeNs) : 0
        let elapsedMs = Int64(deltaNs / 1_000_000)
        let entry = TraceEntry(
            elapsedMs: elapsedMs,
            level: level,
            stage: stage,
            message: message,
            command: command,
            exitCode: exitCode
        )
        entries.append(entry)
        if entries.count > maxEntries {
            entries.removeFirst(entries.count - maxEntries)
        }
        let callback = onEntryCallback
        lock.unlock()

        callback?(entry)
        return entry
    }

    @discardableResult
    public func trace(_ stage: PipelineStage, _ message: String) -> TraceEntry {
        log(level: .trace, stage: stage, message: message)
    }

    @discardableResult
    public func debug(_ stage: PipelineStage, _ message: String) -> TraceEntry {
        log(level: .debug, stage: stage, message: message)
    }

    @discardableResult
    public func cmd(_ stage: PipelineStage, _ message: String, command: String) -> TraceEntry {
        log(level: .cmd, stage: stage, message: message, command: command)
    }

    @discardableResult
    public func stdout(_ stage: PipelineStage, _ line: String) -> TraceEntry {
        log(level: .stdout, stage: stage, message: line)
    }

    @discardableResult
    public func stderr(_ stage: PipelineStage, _ line: String) -> TraceEntry {
        log(level: .stderr, stage: stage, message: line)
    }

    @discardableResult
    public func info(_ stage: PipelineStage, _ message: String) -> TraceEntry {
        log(level: .info, stage: stage, message: message)
    }

    @discardableResult
    public func warn(_ stage: PipelineStage, _ message: String) -> TraceEntry {
        log(level: .warn, stage: stage, message: message)
    }

    @discardableResult
    public func error(_ stage: PipelineStage, _ message: String, exitCode: Int32? = nil) -> TraceEntry {
        log(level: .error, stage: stage, message: message, exitCode: exitCode)
    }

    @discardableResult
    public func assertLog(_ stage: PipelineStage, _ message: String) -> TraceEntry {
        log(level: .assert, stage: stage, message: message)
    }

    public func snapshotEntries(
        minLevel: TraceLevel = .trace,
        stage: PipelineStage? = nil
    ) -> [TraceEntry] {
        lock.lock()
        let current = entries
        lock.unlock()

        return current.filter { entry in
            if entry.level < minLevel { return false }
            if let stage = stage, entry.stage != stage { return false }
            return true
        }
    }

    public static func formatEntry(_ entry: TraceEntry) -> String {
        let elapsed = String(format: "+%07lldms", entry.elapsedMs)
        let levelStr = entry.level.rawValue.padding(toLength: 6, withPad: " ", startingAt: 0)
        let stageStr = entry.stage.rawValue.padding(toLength: 9, withPad: " ", startingAt: 0)
        var line = "[\(elapsed)] [\(levelStr)] [\(stageStr)] \(entry.message)"
        if let command = entry.command, !command.isEmpty {
            line += " | cmd=\(command)"
        }
        if let exitCode = entry.exitCode {
            line += " | rc=\(exitCode)"
        }
        return line
    }

    public func renderHumanReadableLog(snapshot: TraceBundleSnapshot? = nil) -> String {
        let iso = ISO8601DateFormatter()
        var lines: [String] = []
        lines.append("=== AsiWin Installer Trace Report ===")
        lines.append("Exported: \(iso.string(from: snapshot?.exportedAt ?? Date()))")

        if let snap = snapshot {
            lines.append("Mode: \(snap.options.mode.rawValue) | Profile: \(snap.options.bootProfile.rawValue) | WIN_FLAGS: \(snap.options.resolvedWinFlagsHex)")
            if let hw = snap.hardware {
                lines.append("Host: \(hw.modelIdentifier) (\(hw.cpuBrand), \(hw.architecture)) | SoC: \(hw.socProfile.socId) | Serial: \(hw.serialNumber)")
                lines.append("macOS: \(hw.macOSVersion) (\(hw.macOSBuild)) | RAM: \(ByteFormat.gib(hw.ramBytes)) | SIP: \(hw.sipStatus)")
                if let disk = hw.primaryContainer {
                    lines.append("Container: \(disk.containerDisk) (\(disk.apfsPhysicalStore)) total=\(ByteFormat.gib(disk.totalBytes)) free=\(ByteFormat.gib(disk.freeBytes))")
                }
            }
            if let img = snap.selectedImage {
                lines.append("Image: \(img.fileName) [\(img.kind.rawValue)] size=\(ByteFormat.human(img.fileSizeBytes)) arm64=\(img.isARM64Verified)")
            }
            if let plan = snap.partitionPlan {
                lines.append("Plan: target=\(plan.targetVolumeName) (\(plan.apfsPhysicalStore)) targetMacOS=\(ByteFormat.gib(plan.targetMacOSContainerBytes)) winESP=\(ByteFormat.human(plan.winEspBytes)) el2Vault=\(ByteFormat.human(plan.el2VaultBytes)) win11=\(ByteFormat.gib(plan.win11Bytes)) staging=\(plan.stagingVolumeName) \(ByteFormat.gib(plan.stagingBytes)) macOSFreeAfter=\(ByteFormat.gib(plan.macOSRemainingFreeBytes)) macOSFreeAfterReclaim=\(ByteFormat.gib(plan.macOSFreeAfterReclaimBytes))")
            }
            if !snap.preflightChecks.isEmpty {
                lines.append("")
                lines.append("--- Preflight Checks ---")
                for check in snap.preflightChecks {
                    lines.append("[\(check.severity.rawValue)] \(check.title): \(check.detail)")
                }
            }
            if !snap.plannedCommands.isEmpty {
                lines.append("")
                lines.append("--- Planned Commands ---")
                for (idx, cmd) in snap.plannedCommands.enumerated() {
                    let tag = cmd.destructive ? "DESTRUCTIVE" : "READ-ONLY"
                    lines.append("\(idx + 1). [\(cmd.stage.rawValue)][\(tag)] \(cmd.description)")
                    lines.append("    \(cmd.renderedCommandLine)")
                }
            }
            if !snap.recoveryBootCommand.isEmpty {
                lines.append("")
                lines.append("--- 1TR Recovery Boot Command ---")
                lines.append(snap.recoveryBootCommand)
            }
            if !snap.rollbackGuidance.isEmpty {
                lines.append("")
                lines.append("--- Rollback Guidance ---")
                for step in snap.rollbackGuidance {
                    lines.append("- \(step)")
                }
            }
        }

        let traceList = snapshot?.entries ?? snapshotEntries()
        lines.append("")
        lines.append("--- Structured Trace (\(traceList.count) entries) ---")
        for entry in traceList {
            lines.append(Self.formatEntry(entry))
        }
        lines.append("")
        return lines.joined(separator: "\n")
    }

    public func exportBundle(
        to directory: URL,
        snapshot: TraceBundleSnapshot
    ) throws -> (jsonURL: URL, logURL: URL) {
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)

        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.dateFormat = "yyyyMMdd-HHmmss"
        let stamp = formatter.string(from: snapshot.exportedAt)

        let baseName = "asiwin-install-trace-\(stamp)"
        let jsonURL = directory.appendingPathComponent("\(baseName).json")
        let logURL = directory.appendingPathComponent("\(baseName).log")

        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        encoder.dateEncodingStrategy = .iso8601
        let jsonData = try encoder.encode(snapshot)
        try jsonData.write(to: jsonURL, options: .atomic)

        let logText = renderHumanReadableLog(snapshot: snapshot)
        try logText.write(to: logURL, atomically: true, encoding: .utf8)

        return (jsonURL, logURL)
    }
}
