import CryptoKit
import Darwin
import Foundation
import Network
import os

// MARK: - USB-C Companion Setup Wire DTOs

public struct UsbSetupLogLine: Identifiable, Codable, Equatable, Sendable {
    public let id: Int
    public let timestamp: Date
    public let level: String   // "INFO", "OP", "OUT", "WARN", "ERR"
    public let text: String

    public init(id: Int, timestamp: Date = Date(), level: String, text: String) {
        self.id = id
        self.timestamp = timestamp
        self.level = level
        self.text = text
    }
}

public struct UsbSetupHealthResponse: Codable, Equatable, Sendable {
    public let ok: Bool
    public let app: String
    public let version: String
    public let model: String
    public let serial: String
    public let socId: String
    public let port: UInt16
    public let adminAuthorized: Bool
    public let busy: Bool
    public let activeOp: String?
    public let progress: Double
    public let bridgeIPv4: String?
    public let lanIPv4: String?
    public let allowLocalNetwork: Bool
    public let requiresCode: Bool
    public let execEnabled: Bool
    public let token: String
}

public struct UsbSetupExecRequest: Codable, Sendable {
    public let command: String
    public let asRoot: Bool?
    public let cwd: String?
    public let timeoutSeconds: Int?

    public init(command: String, asRoot: Bool? = false, cwd: String? = nil, timeoutSeconds: Int? = nil) {
        self.command = command
        self.asRoot = asRoot
        self.cwd = cwd
        self.timeoutSeconds = timeoutSeconds
    }
}

public struct UsbSetupExecStartResponse: Codable, Equatable, Sendable {
    public let ok: Bool
    public let jobId: Int?
    public let asRoot: Bool
    public let started: Bool
    public let error: String?
}

public struct UsbSetupJobSnapshot: Codable, Equatable, Sendable {
    public let ok: Bool
    public let id: Int
    public let command: String
    public let asRoot: Bool
    public let cwd: String?
    public let running: Bool
    public let cancelled: Bool
    public let exitCode: Int32?
    public let startedAt: Date
    public let finishedAt: Date?
    public let output: String
    public let outputBytes: Int
    public let nextOffset: Int
}

public struct UsbSetupJobSummary: Codable, Equatable, Sendable {
    public let id: Int
    public let command: String
    public let asRoot: Bool
    public let running: Bool
    public let cancelled: Bool
    public let exitCode: Int32?
    public let startedAt: Date
    public let finishedAt: Date?
    public let outputBytes: Int
}

public struct UsbSetupJobListResponse: Codable, Equatable, Sendable {
    public let ok: Bool
    public let jobs: [UsbSetupJobSummary]
}

public struct UsbSetupDiagResponse: Codable, Sendable {
    public let capturedAt: Date
    public let hardware: HardwareSnapshot
    public let diskutilList: String
    public let diskutilApfsList: String
    public let apfsLimitsByStore: [String: String]
    public let tmSnapshots: String
    public let dfOutput: String
    public let volumesList: String
    public let lastLiveInstallLog: String?
    public let bundledQcow2Helper: String?
    public let discoveredImages: [WindowsImageInfo]
    public let assets: AssetInventory
}

public struct UsbSetupStatusResponse: Codable, Equatable, Sendable {
    public let ok: Bool
    public let adminAuthorized: Bool
    public let busy: Bool
    public let activeOp: String?
    public let progress: Double
    public let lastExitCode: Int32?
    public let lastError: String?
    public let logCount: Int
    public let bridgeIPv4: String?
}

public struct UsbSetupOpRequest: Codable, Sendable {
    public let op: String
    public let store: String?
    public let slice: String?
    public let physicalDisk: String?
    public let targetBytes: UInt64?
    public let afterTarget: String?
    public let fs: String?
    public let label: String?
    public let sizeArg: String?
    public let srcPath: String?
    public let bundleRoot: String?
    public let bootBinPath: String?
    public let thinBytes: UInt64?
    public let confirm: String?
}

public struct UsbSetupOpResponse: Codable, Equatable, Sendable {
    public let ok: Bool
    public let op: String
    public let started: Bool
    public let message: String?
    public let error: String?
}

public struct UsbSetupLogsResponse: Codable, Equatable, Sendable {
    public let nextIndex: Int
    public let lines: [UsbSetupLogLine]
}

public struct UsbSetupUploadResponse: Codable, Equatable, Sendable {
    public let ok: Bool
    public let path: String?
    public let bytes: Int?
    public let sha256: String?
    public let error: String?
}

// MARK: - Strict Operation Validator (Zero Arbitrary Shell)

public enum UsbSetupValidator {
    private static let allowedOps: Set<String> = [
        "thin_snapshots",
        "erase_slice",
        "expand_apfs",
        "resize_apfs",
        "add_partition",
        "deploy_qcow2",
        "stage_bundle",
        "verify_install",
        "rollback_all"
    ]

    private static let allowedFs: Set<String> = ["ExFAT", "MS-DOS"]
    private static let allowedLabels: Set<String> = ["ASIWIN_TMP", "WINESP", "WIN11"]
    private static let allowedAfterVolumes: Set<String> = ["/Volumes/ASIWIN_TMP", "/Volumes/WINESP"]

    public static func isSlice(_ value: String) -> Bool {
        value.range(of: #"^disk\d+s\d+$"#, options: .regularExpression) != nil
    }

    public static func isWholeDisk(_ value: String) -> Bool {
        value.range(of: #"^disk\d+$"#, options: .regularExpression) != nil
    }

    public static func isProtectedInternalSlice(_ slice: String) -> Bool {
        slice == "disk0s1" || slice == "disk0s2" || slice == "disk0s3"
    }

    public static func isSafePath(_ path: String) -> Bool {
        guard path.hasPrefix("/"), !path.isEmpty else { return false }
        let bad = [";", "|", "&", "`", "$(", "\n", "\r", ">", "<", "\0", "'", "\""]
        for tok in bad where path.contains(tok) { return false }
        if path == ".." || path.hasPrefix("../") || path.hasSuffix("/..") || path.contains("/../") {
            return false
        }
        return true
    }

    public static func validate(_ req: UsbSetupOpRequest) -> String? {
        let op = req.op.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard allowedOps.contains(op) else {
            return "Неразрешённая операция '\(req.op)'. Допустимы только штатные операции AsiWin."
        }

        switch op {
        case "thin_snapshots":
            if let b = req.thinBytes, b == 0 { return "thinBytes должно быть > 0" }
            return nil

        case "erase_slice":
            guard let slice = req.slice, isSlice(slice) else {
                return "Некорректный идентификатор раздела slice (ожидается diskNsM)."
            }
            if isProtectedInternalSlice(slice) {
                return "ЗАПРЕЩЕНО удалять системный раздел Apple Silicon (\(slice))."
            }
            return nil

        case "expand_apfs":
            guard let store = req.store, isSlice(store) else {
                return "Некорректный APFS physical store (ожидается diskNsM)."
            }
            return nil

        case "resize_apfs":
            guard let store = req.store, isSlice(store) else {
                return "Некорректный APFS physical store."
            }
            guard let target = req.targetBytes, target >= 20 * SafetyPolicy.gibBytes else {
                return "targetBytes слишком мал (минимум 20 ГБ)."
            }
            // Enforce live APFS MinimumSizeNoGuard + 1 GiB floor when limits are queryable
            if let lim = HardwareInspector.queryAPFSResizeLimits(for: store) {
                let floorBytes = lim.minimumSizeNoGuard + SafetyPolicy.gibBytes
                if target < floorBytes {
                    return "Целевой размер APFS (\(ByteFormat.gib(target))) ниже физического порога ядра APFS (\(ByteFormat.gib(floorBytes))). Сначала очистите снимки Time Machine (thin_snapshots)."
                }
            }
            return nil

        case "add_partition":
            guard let after = req.afterTarget, (isSlice(after) || allowedAfterVolumes.contains(after)) else {
                return "Некорректный afterTarget (допустим diskNsM, /Volumes/ASIWIN_TMP или /Volumes/WINESP)."
            }
            guard let fs = req.fs, allowedFs.contains(fs) else {
                return "Недопустимая ФС (допустимы ExFAT или MS-DOS)."
            }
            guard let label = req.label, allowedLabels.contains(label) else {
                return "Недопустимая метка раздела (допустимы ASIWIN_TMP, WINESP, WIN11)."
            }
            guard let sz = req.sizeArg,
                  (sz == "0" || sz.range(of: #"^\d+B$"#, options: .regularExpression) != nil) else {
                return "Некорректный размер sizeArg (ожидается '<bytes>B' или '0')."
            }
            return nil

        case "deploy_qcow2":
            guard let src = req.srcPath, isSafePath(src), src.lowercased().hasSuffix(".qcow2") else {
                return "Некорректный путь к .qcow2 файлу."
            }
            guard FileManager.default.fileExists(atPath: src) else {
                return "Файл QCOW2 не найден: \(src)"
            }
            return nil

        case "stage_bundle":
            guard let root = req.bundleRoot, isSafePath(root), FileManager.default.fileExists(atPath: root) else {
                return "Не найден каталог бандла bundleRoot."
            }
            guard let boot = req.bootBinPath, isSafePath(boot), FileManager.default.fileExists(atPath: boot) else {
                return "Не найден загрузчик bootBinPath."
            }
            return nil

        case "verify_install":
            guard let disk = req.physicalDisk, isWholeDisk(disk) else {
                return "Некорректный physicalDisk (ожидается diskN)."
            }
            return nil

        case "rollback_all":
            guard let disk = req.physicalDisk, isWholeDisk(disk),
                  let store = req.store, isSlice(store) else {
                return "Некорректные physicalDisk/store для отката."
            }
            return nil

        default:
            return "Неизвестная операция."
        }
    }

    public static func isLinkLocalOrLoopbackHost(_ rawHost: String) -> Bool {
        var host = rawHost.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if host.hasPrefix("::ffff:") {
            host = String(host.dropFirst("::ffff:".count))
        }
        if let pct = host.firstIndex(of: "%") {
            host = String(host[..<pct])
        }
        if host == "127.0.0.1" || host == "::1" || host == "localhost" {
            return true
        }
        if host.hasPrefix("169.254.") {
            return true
        }
        if host.hasPrefix("fe80:") || host.hasPrefix("fe8") || host.hasPrefix("fe9") || host.hasPrefix("fea") || host.hasPrefix("feb") {
            return true
        }
        return false
    }

    public static func isPrivateLANHost(_ rawHost: String) -> Bool {
        var host = rawHost.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if host.hasPrefix("::ffff:") {
            host = String(host.dropFirst("::ffff:".count))
        }
        if let pct = host.firstIndex(of: "%") {
            host = String(host[..<pct])
        }
        let octets = host.split(separator: ".").compactMap { Int($0) }
        guard octets.count == 4, octets.allSatisfy({ (0...255).contains($0) }) else {
            return false
        }
        if octets[0] == 10 { return true }
        if octets[0] == 192 && octets[1] == 168 { return true }
        if octets[0] == 172 && (16...31).contains(octets[1]) { return true }
        return false
    }
}

private final class ManagedExecJob {
    let id: Int
    let command: String
    let asRoot: Bool
    let cwd: String?
    let startedAt: Date
    var finishedAt: Date?
    var running: Bool = true
    var cancelled: Bool = false
    var exitCode: Int32? = nil
    var outputData = Data()
    var process: Process? = nil

    init(id: Int, command: String, asRoot: Bool, cwd: String?) {
        self.id = id
        self.command = command
        self.asRoot = asRoot
        self.cwd = cwd
        self.startedAt = Date()
    }

    func appendOutput(_ chunk: Data) {
        outputData.append(chunk)
        // Cap per-job memory buffer at 16 MiB (keep tail)
        let cap = 16 * 1024 * 1024
        if outputData.count > cap {
            outputData.removeFirst(outputData.count - cap)
        }
    }

    func summary() -> UsbSetupJobSummary {
        UsbSetupJobSummary(
            id: id,
            command: command,
            asRoot: asRoot,
            running: running,
            cancelled: cancelled,
            exitCode: exitCode,
            startedAt: startedAt,
            finishedAt: finishedAt,
            outputBytes: outputData.count
        )
    }

    func snapshot(from offset: Int) -> UsbSetupJobSnapshot {
        let safeOff = max(0, min(offset, outputData.count))
        let slice = outputData.subdata(in: safeOff..<outputData.count)
        let text = String(decoding: slice, as: UTF8.self)
        return UsbSetupJobSnapshot(
            ok: true,
            id: id,
            command: command,
            asRoot: asRoot,
            cwd: cwd,
            running: running,
            cancelled: cancelled,
            exitCode: exitCode,
            startedAt: startedAt,
            finishedAt: finishedAt,
            output: text,
            outputBytes: outputData.count,
            nextOffset: outputData.count
        )
    }
}

// MARK: - Single-Touch-ID Persistent Root Worker Controller + USB-C HTTP Server

@MainActor
public final class UsbSetupController: ObservableObject {
    nonisolated public static let defaultPort: UInt16 = 18422
    nonisolated public static let bonjourType = "_asiwin-usb._tcp"

    @Published public var modelIdentifier: String = "Mac"
    @Published public var serialNumber: String = "—"
    @Published public var socName: String = "Apple Silicon"
    @Published public var socId: String = "t8112"
    @Published public var bridgeIPv4: String? = nil
    @Published public var bridgeConnected: Bool = false
    @Published public var lanIPv4: String? = nil
    @Published public var allowLocalNetwork: Bool = false {
        didSet {
            let enabled = allowLocalNetwork
            allowLocalNetworkLock.withLock { $0 = enabled }
            appendLog(
                "INFO",
                allowLocalNetwork
                    ? "Включён резервный доступ по локальной сети Wi-Fi (требуется код сессии \(pairingShortCode))."
                    : "Доступ ограничен только прямым кабелем USB-C (Thunderbolt Bridge)."
            )
        }
    }
    @Published public var serverRunning: Bool = false
    @Published public var boundPort: UInt16 = defaultPort
    @Published public var adminAuthorized: Bool = false
    @Published public var isRequestingAdmin: Bool = false
    @Published public var busy: Bool = false
    @Published public var activeOp: String? = nil
    @Published public var progress: Double = 0.0
    @Published public var lastExitCode: Int32? = nil
    @Published public var lastError: String? = nil
    @Published public var logs: [UsbSetupLogLine] = []

    public let sessionToken: String
    public var pairingShortCode: String { String(sessionToken.prefix(6)).uppercased() }

    private let allowLocalNetworkLock = OSAllocatedUnfairLock(initialState: false)
    private var listener: NWListener?
    private let listenerQueue = DispatchQueue(label: "dev.asiwin.usbsetup.listener")
    private var bridgePollTimer: Timer?

    // Single-Touch-ID root worker IPC directory + managed remote exec jobs
    private var sessionDir: URL?
    private var workerProcess: Process?
    private var opWatchTask: Task<Void, Never>?
    private var nextJobId: Int = 1
    private var jobs: [Int: ManagedExecJob] = [:]
    private var jobOrder: [Int] = []
    private var activeRootJobId: Int? = nil

    public init(port: UInt16 = defaultPort) {
        var bytes = [UInt8](repeating: 0, count: 16)
        _ = SecRandomCopyBytes(kSecRandomDefault, bytes.count, &bytes)
        self.sessionToken = bytes.map { String(format: "%02x", $0) }.joined()
        self.boundPort = port
    }

    public func start() {
        refreshHostSummary()
        startListener()
        bridgePollTimer?.invalidate()
        bridgePollTimer = Timer.scheduledTimer(withTimeInterval: 2.0, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.refreshBridgeLinkStatus()
            }
        }
    }

    public func shutdown() {
        bridgePollTimer?.invalidate()
        bridgePollTimer = nil
        for job in jobs.values where job.running && !job.asRoot {
            if let p = job.process, p.isRunning {
                p.terminate()
            }
        }
        stopAdminWorker()
        listener?.cancel()
        listener = nil
        serverRunning = false
    }

    public func appendLog(_ level: String, _ text: String) {
        let entry = UsbSetupLogLine(id: logs.count, level: level, text: text)
        logs.append(entry)
        if logs.count > 2000 {
            logs.removeFirst(logs.count - 2000)
        }
    }

    public func refreshHostSummary() {
        Task.detached(priority: .userInitiated) {
            let hw = HardwareInspector.captureSnapshot()
            let ipv4 = Self.detectThunderboltBridgeIPv4()
            let lan = Self.detectLANIPv4()
            await MainActor.run { [weak self] in
                guard let self else { return }
                self.modelIdentifier = hw.modelIdentifier
                self.serialNumber = hw.serialNumber
                self.socName = hw.socProfile.marketingName
                self.socId = hw.socProfile.socId
                self.bridgeIPv4 = ipv4
                self.bridgeConnected = (ipv4 != nil)
                self.lanIPv4 = lan
                self.appendLog("INFO", "Обнаружен \(hw.socProfile.marketingName) (\(hw.modelIdentifier)), SoC=\(hw.socProfile.socId), S/N=\(hw.serialNumber)")
                if let ip = ipv4 {
                    self.appendLog("INFO", "USB-C Thunderbolt Bridge активен: \(ip):\(self.boundPort)")
                } else {
                    self.appendLog("INFO", "Ожидание подключения USB-C кабеля (Thunderbolt Bridge)…")
                }
            }
        }
    }

    public func refreshBridgeLinkStatus() {
        Task.detached(priority: .utility) {
            let ipv4 = Self.detectThunderboltBridgeIPv4()
            let lan = Self.detectLANIPv4()
            await MainActor.run { [weak self] in
                guard let self else { return }
                let wasConnected = self.bridgeConnected
                self.bridgeIPv4 = ipv4
                self.bridgeConnected = (ipv4 != nil)
                self.lanIPv4 = lan
                if !wasConnected, let ip = ipv4 {
                    self.appendLog("INFO", "USB-C Thunderbolt Bridge подключён: \(ip):\(self.boundPort)")
                }
            }
        }
    }

    nonisolated public static func detectThunderboltBridgeIPv4() -> String? {
        detectInterfaceIPv4("bridge0")
    }

    nonisolated public static func detectLANIPv4() -> String? {
        for iface in ["en0", "en1", "en2", "en3", "en4", "en5"] {
            if let ip = detectInterfaceIPv4(iface), UsbSetupValidator.isPrivateLANHost(ip) {
                return ip
            }
        }
        return nil
    }

    nonisolated private static func detectInterfaceIPv4(_ iface: String) -> String? {
        let res = HardwareInspector.runReadOnlyCommand("/sbin/ifconfig", arguments: [iface], timeoutSeconds: 2.0)
        guard res.exitCode == 0 else { return nil }
        for line in res.stdout.split(separator: "\n") {
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            if trimmed.hasPrefix("inet ") {
                let parts = trimmed.split(separator: " ")
                if parts.count >= 2 {
                    return String(parts[1])
                }
            }
        }
        return nil
    }

    // MARK: - Single-Touch-ID Root Worker Lifecycle

    public func requestAdminAuthorization() {
        guard !adminAuthorized && !isRequestingAdmin else { return }
        isRequestingAdmin = true
        lastError = nil

        let dir = URL(fileURLWithPath: "/tmp/asiwin-usb-session-\(UUID().uuidString)", isDirectory: true)
        let workerScript = dir.appendingPathComponent("worker.sh")
        let readyFile = dir.appendingPathComponent("worker.ready")
        let helperPath = HardwareInspector.locateQcow2Converter() ?? ""

        do {
            try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
            try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: dir.path)
            let scriptBody = Self.renderRootWorkerScript(sessionDir: dir.path, qcow2HelperPath: helperPath, targetUid: getuid())
            try scriptBody.write(to: workerScript, atomically: true, encoding: .utf8)
            try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: workerScript.path)
        } catch {
            isRequestingAdmin = false
            lastError = "Не удалось подготовить USB-C worker: \(error.localizedDescription)"
            appendLog("ERR", lastError ?? "")
            return
        }

        self.sessionDir = dir
        appendLog("INFO", "Запрос однократного подтверждения администратора (Touch ID / пароль)…")

        let prompt = "AsiWin USB Setup: разрешить безопасную настройку разделов и установку Windows 11 с подключённого по USB-C Mac."
        let osa = "do shell script \"'\(workerScript.path)' >/dev/null 2>&1\" with prompt \"\(prompt)\" with administrator privileges"

        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
        proc.arguments = ["-e", osa]
        let errPipe = Pipe()
        proc.standardError = errPipe
        proc.standardOutput = Pipe()
        self.workerProcess = proc

        do {
            try proc.run()
        } catch {
            isRequestingAdmin = false
            lastError = "Не удалось запустить запрос прав администратора: \(error.localizedDescription)"
            appendLog("ERR", lastError ?? "")
            try? FileManager.default.removeItem(at: dir)
            self.sessionDir = nil
            return
        }

        Task { @MainActor [weak self] in
            guard let self else { return }
            let deadline = Date().addingTimeInterval(120)
            while proc.isRunning && Date() < deadline {
                if FileManager.default.fileExists(atPath: readyFile.path) {
                    self.isRequestingAdmin = false
                    self.adminAuthorized = true
                    self.appendLog("INFO", "✓ Доступ администратора активен. Основной Mac может выполнить настройку и установку по USB-C.")
                    return
                }
                try? await Task.sleep(nanoseconds: 150_000_000)
            }
            self.isRequestingAdmin = false
            if !self.adminAuthorized {
                let errData = errPipe.fileHandleForReading.readDataToEndOfFile()
                let errText = String(decoding: errData, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
                self.lastError = errText.contains("(-128)") ? "Подтверждение администратора отменено пользователем." : (errText.isEmpty ? "Не удалось получить права администратора." : errText)
                self.appendLog("WARN", self.lastError ?? "Доступ администратора не получен.")
                self.stopAdminWorker()
            }
        }
    }

    public func stopAdminWorker() {
        opWatchTask?.cancel()
        opWatchTask = nil
        if let dir = sessionDir {
            try? Data("cancel\n".utf8).write(to: dir.appendingPathComponent("cancel"))
            try? Data("stop\n".utf8).write(to: dir.appendingPathComponent("stop"))
        }
        if let proc = workerProcess, proc.isRunning {
            DispatchQueue.global().asyncAfter(deadline: .now() + 1.5) {
                if proc.isRunning { proc.terminate() }
            }
        }
        workerProcess = nil
        if let dir = sessionDir {
            DispatchQueue.global().asyncAfter(deadline: .now() + 2.0) {
                try? FileManager.default.removeItem(at: dir)
            }
        }
        sessionDir = nil
        adminAuthorized = false
        isRequestingAdmin = false
        busy = false
        activeOp = nil
        appendLog("WARN", "Сессия USB-C помощника остановлена.")
    }

    public func cancelCurrentOperation() {
        cancelJob(id: nil)
    }

    public func cancelJob(id: Int?) {
        if let id, let job = jobs[id] {
            if !job.running { return }
            job.cancelled = true
            if !job.asRoot {
                if let proc = job.process, proc.isRunning {
                    let pid = proc.processIdentifier
                    Task.detached(priority: .utility) {
                        _ = HardwareInspector.runReadOnlyCommand("/usr/bin/pkill", arguments: ["-TERM", "-P", "\(pid)"], timeoutSeconds: 2.0)
                        proc.terminate()
                        try? await Task.sleep(nanoseconds: 1_000_000_000)
                        if proc.isRunning {
                            _ = HardwareInspector.runReadOnlyCommand("/usr/bin/pkill", arguments: ["-KILL", "-P", "\(pid)"], timeoutSeconds: 2.0)
                            kill(pid, SIGKILL)
                        }
                    }
                }
                appendLog("WARN", "Отправлен сигнал остановки команды #\(id)…")
                return
            }
        }
        if let dir = sessionDir, busy {
            if let rootId = activeRootJobId {
                jobs[rootId]?.cancelled = true
            }
            try? Data("cancel\n".utf8).write(to: dir.appendingPathComponent("cancel"))
            appendLog("WARN", "Отправлен сигнал отмены текущей операции (\(activeOp ?? "op"))…")
        }
    }

    private func registerJob(command: String, asRoot: Bool, cwd: String?) -> ManagedExecJob {
        let id = nextJobId
        nextJobId += 1
        let job = ManagedExecJob(id: id, command: command, asRoot: asRoot, cwd: cwd)
        jobs[id] = job
        jobOrder.append(id)
        if jobOrder.count > 100 {
            let old = jobOrder.removeFirst()
            if jobs[old]?.running == false {
                jobs.removeValue(forKey: old)
            }
        }
        return job
    }

    public func jobSnapshot(id: Int, offset: Int) -> UsbSetupJobSnapshot? {
        jobs[id]?.snapshot(from: offset)
    }

    public func jobList() -> UsbSetupJobListResponse {
        let list = jobOrder.compactMap { jobs[$0]?.summary() }
        return UsbSetupJobListResponse(ok: true, jobs: list)
    }

    public func dispatchExec(_ req: UsbSetupExecRequest) -> UsbSetupExecStartResponse {
        let cmd = req.command.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !cmd.isEmpty else {
            return UsbSetupExecStartResponse(ok: false, jobId: nil, asRoot: req.asRoot ?? false, started: false, error: "Пустая команда.")
        }
        let asRoot = req.asRoot ?? false
        let timeoutSec = max(0, req.timeoutSeconds ?? 0)
        let shortCmd = cmd.replacingOccurrences(of: "\n", with: " ").prefix(96)

        if asRoot {
            guard adminAuthorized, let dir = sessionDir else {
                return UsbSetupExecStartResponse(ok: false, jobId: nil, asRoot: true, started: false, error: "Для root-команды на целевом Mac сначала нажмите «Разрешить настройку по USB-C (Touch ID)».")
            }
            guard !busy else {
                return UsbSetupExecStartResponse(ok: false, jobId: nil, asRoot: true, started: false, error: "Root-воркер уже занят: \(activeOp ?? "op").")
            }

            let job = registerJob(command: cmd, asRoot: true, cwd: req.cwd)
            let execScript = dir.appendingPathComponent("exec_cmd.sh")
            let respLog = dir.appendingPathComponent("resp.log")
            let respDone = dir.appendingPathComponent("resp.done")
            let reqEnv = dir.appendingPathComponent("req.env")
            let reqReady = dir.appendingPathComponent("req.ready")
            let cancelFile = dir.appendingPathComponent("cancel")

            try? FileManager.default.removeItem(at: respDone)
            try? FileManager.default.removeItem(at: cancelFile)
            try? Data().write(to: respLog)

            let q: (String) -> String = { "'\($0.replacingOccurrences(of: "'", with: "'\\''"))'" }
            var scriptBody = "#!/bin/bash\nset -o pipefail\n"
            if let cwd = req.cwd, !cwd.isEmpty {
                scriptBody += "cd \(q(cwd)) || exit 1\n"
            }
            scriptBody += cmd + "\n"

            do {
                try scriptBody.write(to: execScript, atomically: true, encoding: .utf8)
                try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: execScript.path)
                let envLines = "OP_NAME='exec'\nOP_TIMEOUT='\(timeoutSec)'\n"
                try envLines.write(to: reqEnv, atomically: true, encoding: .utf8)
                try Data("go\n".utf8).write(to: reqReady, options: .atomic)
            } catch {
                job.running = false
                job.exitCode = 1
                job.finishedAt = Date()
                return UsbSetupExecStartResponse(ok: false, jobId: job.id, asRoot: true, started: false, error: "Ошибка IPC: \(error.localizedDescription)")
            }

            busy = true
            activeOp = "root #\(job.id): \(shortCmd)"
            activeRootJobId = job.id
            progress = 0.05
            lastExitCode = nil
            lastError = nil
            appendLog("EXEC", "[root #\(job.id)] $ \(cmd)")

            opWatchTask?.cancel()
            opWatchTask = Task { @MainActor [weak self] in
                guard let self else { return }
                var offset: UInt64 = 0
                var carry = ""

                @MainActor
                func drain() {
                    guard let fh = FileHandle(forReadingAtPath: respLog.path) else { return }
                    defer { try? fh.close() }
                    do {
                        try fh.seek(toOffset: offset)
                        let chunk = try fh.readToEnd() ?? Data()
                        if !chunk.isEmpty {
                            offset += UInt64(chunk.count)
                            job.appendOutput(chunk)
                            carry += String(decoding: chunk, as: UTF8.self)
                                .replacingOccurrences(of: "\r\n", with: "\n")
                                .replacingOccurrences(of: "\r", with: "\n")
                            var parts = carry.components(separatedBy: "\n")
                            if !carry.hasSuffix("\n") {
                                carry = parts.popLast() ?? ""
                            } else {
                                carry = ""
                            }
                            for line in parts where !line.trimmingCharacters(in: .whitespaces).isEmpty {
                                let clean = line.trimmingCharacters(in: .whitespaces)
                                if let range = clean.range(of: #"\(\s*(\d{1,3}(?:\.\d+)?)\s*/\s*100%\)"#, options: .regularExpression) {
                                    let digits = String(clean[range])
                                        .replacingOccurrences(of: "(", with: "")
                                        .components(separatedBy: "/").first?
                                        .trimmingCharacters(in: .whitespaces) ?? ""
                                    if let pct = Double(digits) {
                                        self.progress = max(0.05, min(0.99, pct / 100.0))
                                    }
                                }
                                self.appendLog("OUT", clean)
                            }
                        }
                    } catch {}
                }

                while !FileManager.default.fileExists(atPath: respDone.path) {
                    drain()
                    if self.workerProcess?.isRunning == false { break }
                    try? await Task.sleep(nanoseconds: 100_000_000)
                }
                drain()
                if !carry.trimmingCharacters(in: .whitespaces).isEmpty {
                    self.appendLog("OUT", carry.trimmingCharacters(in: .whitespaces))
                }

                let rcStr = (try? String(contentsOf: respDone, encoding: .utf8))?.trimmingCharacters(in: .whitespacesAndNewlines) ?? "1"
                let rc = Int32(rcStr) ?? 1
                job.exitCode = rc
                job.running = false
                job.finishedAt = Date()
                self.lastExitCode = rc
                self.progress = (rc == 0) ? 1.0 : self.progress
                if rc == 0 {
                    self.appendLog("INFO", "✓ [root #\(job.id)] завершено (rc=0).")
                } else {
                    self.lastError = "[root #\(job.id)] завершилось с кодом \(rc)."
                    self.appendLog("ERR", self.lastError ?? "")
                }
                self.busy = false
                self.activeOp = nil
                self.activeRootJobId = nil
            }

            return UsbSetupExecStartResponse(ok: true, jobId: job.id, asRoot: true, started: true, error: nil)
        }

        // User-mode command: runs directly via Foundation.Process (no Touch ID needed for read/user commands)
        let job = registerJob(command: cmd, asRoot: false, cwd: req.cwd)
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/bin/bash")
        proc.arguments = ["-c", cmd]
        if let cwd = req.cwd, !cwd.isEmpty {
            proc.currentDirectoryURL = URL(fileURLWithPath: cwd, isDirectory: true)
        }
        var env = ProcessInfo.processInfo.environment
        env["PATH"] = "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
        if let helper = HardwareInspector.locateQcow2Converter() {
            env["ASIWIN_QCOW2_HELPER"] = helper
        }
        proc.environment = env

        let pipe = Pipe()
        proc.standardOutput = pipe
        proc.standardError = pipe
        proc.standardInput = FileHandle.nullDevice
        job.process = proc

        do {
            try proc.run()
        } catch {
            job.running = false
            job.exitCode = 127
            job.finishedAt = Date()
            return UsbSetupExecStartResponse(ok: false, jobId: job.id, asRoot: false, started: false, error: "Не удалось запустить команду: \(error.localizedDescription)")
        }

        appendLog("EXEC", "[user #\(job.id)] $ \(cmd)")

        if timeoutSec > 0 {
            Task { @MainActor [weak self] in
                try? await Task.sleep(nanoseconds: UInt64(timeoutSec) * 1_000_000_000)
                if job.running {
                    self?.appendLog("WARN", "[user #\(job.id)] таймаут \(timeoutSec)с — остановка…")
                    self?.cancelJob(id: job.id)
                }
            }
        }

        let readHandle = pipe.fileHandleForReading
        Task.detached(priority: .userInitiated) { [weak self] in
            var carry = ""
            while true {
                let chunk = readHandle.availableData
                if chunk.isEmpty { break }
                let chunkCopy = chunk
                let text = String(decoding: chunkCopy, as: UTF8.self)
                    .replacingOccurrences(of: "\r\n", with: "\n")
                    .replacingOccurrences(of: "\r", with: "\n")
                carry += text
                var parts = carry.components(separatedBy: "\n")
                if !carry.hasSuffix("\n") {
                    carry = parts.popLast() ?? ""
                } else {
                    carry = ""
                }
                let lines = parts.map { $0.trimmingCharacters(in: .whitespaces) }.filter { !$0.isEmpty }
                await MainActor.run {
                    job.appendOutput(chunkCopy)
                    for l in lines {
                        self?.appendLog("OUT", l)
                    }
                }
            }
            try? readHandle.close()
            proc.waitUntilExit()
            let rc = proc.terminationStatus
            let tail = carry.trimmingCharacters(in: .whitespaces)
            await MainActor.run {
                if !tail.isEmpty {
                    self?.appendLog("OUT", tail)
                }
                job.exitCode = job.cancelled ? 130 : rc
                job.running = false
                job.finishedAt = Date()
                job.process = nil
                self?.lastExitCode = job.exitCode
                if job.exitCode == 0 {
                    self?.appendLog("INFO", "✓ [user #\(job.id)] завершено (rc=0).")
                } else {
                    self?.appendLog("WARN", "[user #\(job.id)] завершено с кодом \(job.exitCode ?? rc).")
                }
            }
        }

        return UsbSetupExecStartResponse(ok: true, jobId: job.id, asRoot: false, started: true, error: nil)
    }

    public func dispatchOperation(_ req: UsbSetupOpRequest) -> UsbSetupOpResponse {
        guard adminAuthorized, let dir = sessionDir else {
            return UsbSetupOpResponse(ok: false, op: req.op, started: false, message: nil, error: "На целевом Mac ещё не нажата кнопка «Разрешить настройку по USB-C (Touch ID)».")
        }
        guard !busy else {
            return UsbSetupOpResponse(ok: false, op: req.op, started: false, message: nil, error: "Уже выполняется операция: \(activeOp ?? "unknown").")
        }
        if let err = UsbSetupValidator.validate(req) {
            appendLog("ERR", "Заблокирована операция \(req.op): \(err)")
            return UsbSetupOpResponse(ok: false, op: req.op, started: false, message: nil, error: err)
        }

        let op = req.op.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let respLog = dir.appendingPathComponent("resp.log")
        let respDone = dir.appendingPathComponent("resp.done")
        let reqEnv = dir.appendingPathComponent("req.env")
        let reqReady = dir.appendingPathComponent("req.ready")
        let cancelFile = dir.appendingPathComponent("cancel")

        try? FileManager.default.removeItem(at: respDone)
        try? FileManager.default.removeItem(at: cancelFile)
        try? Data().write(to: respLog)

        let esc: (String?) -> String = { v in
            let s = v ?? ""
            return "'\(s.replacingOccurrences(of: "'", with: "'\\''"))'"
        }
        let envLines = [
            "OP_NAME=\(esc(op))",
            "OP_STORE=\(esc(req.store))",
            "OP_SLICE=\(esc(req.slice))",
            "OP_DISK=\(esc(req.physicalDisk))",
            "OP_TARGET_BYTES=\(esc(req.targetBytes.map(String.init)))",
            "OP_AFTER=\(esc(req.afterTarget))",
            "OP_FS=\(esc(req.fs))",
            "OP_LABEL=\(esc(req.label))",
            "OP_SIZE=\(esc(req.sizeArg))",
            "OP_SRC=\(esc(req.srcPath))",
            "OP_BUNDLE=\(esc(req.bundleRoot))",
            "OP_BOOT=\(esc(req.bootBinPath))",
            "OP_THIN_BYTES=\(esc(req.thinBytes.map(String.init) ?? "50000000000"))"
        ].joined(separator: "\n") + "\n"

        do {
            try envLines.write(to: reqEnv, atomically: true, encoding: .utf8)
            try Data("go\n".utf8).write(to: reqReady, options: .atomic)
        } catch {
            return UsbSetupOpResponse(ok: false, op: op, started: false, message: nil, error: "Ошибка IPC: \(error.localizedDescription)")
        }

        busy = true
        activeOp = op
        progress = 0.05
        lastExitCode = nil
        lastError = nil
        appendLog("OP", "▶ Выполнение операции: \(op)")

        opWatchTask?.cancel()
        opWatchTask = Task { @MainActor [weak self] in
            guard let self else { return }
            var offset: UInt64 = 0
            var carry = ""

            @MainActor
            func drain() {
                guard let fh = FileHandle(forReadingAtPath: respLog.path) else { return }
                defer { try? fh.close() }
                do {
                    try fh.seek(toOffset: offset)
                    let chunk = try fh.readToEnd() ?? Data()
                    if !chunk.isEmpty {
                        offset += UInt64(chunk.count)
                        carry += String(decoding: chunk, as: UTF8.self)
                            .replacingOccurrences(of: "\r\n", with: "\n")
                            .replacingOccurrences(of: "\r", with: "\n")
                        var parts = carry.components(separatedBy: "\n")
                        if !carry.hasSuffix("\n") {
                            carry = parts.popLast() ?? ""
                        } else {
                            carry = ""
                        }
                        for line in parts where !line.trimmingCharacters(in: .whitespaces).isEmpty {
                            let clean = line.trimmingCharacters(in: .whitespaces)
                            if let range = clean.range(of: #"\(\s*(\d{1,3}(?:\.\d+)?)\s*/\s*100%\)"#, options: .regularExpression) {
                                let digits = String(clean[range])
                                    .replacingOccurrences(of: "(", with: "")
                                    .components(separatedBy: "/").first?
                                    .trimmingCharacters(in: .whitespaces) ?? ""
                                if let pct = Double(digits) {
                                    self.progress = max(0.05, min(0.99, pct / 100.0))
                                }
                            }
                            self.appendLog("OUT", clean)
                        }
                    }
                } catch {}
            }

            while !FileManager.default.fileExists(atPath: respDone.path) {
                drain()
                if self.workerProcess?.isRunning == false {
                    break
                }
                try? await Task.sleep(nanoseconds: 150_000_000)
            }
            drain()
            if !carry.trimmingCharacters(in: .whitespaces).isEmpty {
                self.appendLog("OUT", carry.trimmingCharacters(in: .whitespaces))
            }

            let rcStr = (try? String(contentsOf: respDone, encoding: .utf8))?.trimmingCharacters(in: .whitespacesAndNewlines) ?? "1"
            let rc = Int32(rcStr) ?? 1
            self.lastExitCode = rc
            self.progress = (rc == 0) ? 1.0 : self.progress
            if rc == 0 {
                self.appendLog("INFO", "✓ Операция \(op) завершена успешно (rc=0).")
            } else {
                self.lastError = "Операция \(op) завершилась с кодом \(rc)."
                self.appendLog("ERR", self.lastError ?? "")
            }
            self.busy = false
            self.activeOp = nil
        }

        return UsbSetupOpResponse(ok: true, op: op, started: true, message: "Операция \(op) запущена.", error: nil)
    }

    // MARK: - Whitelisted Zero-Python Root Worker Bash Script

    nonisolated public static func renderRootWorkerScript(
        sessionDir: String,
        qcow2HelperPath: String,
        targetUid: uid_t
    ) -> String {
        let q: (String) -> String = { "'\($0.replacingOccurrences(of: "'", with: "'\\''"))'" }
        return """
        #!/bin/bash
        set -uo pipefail
        exec </dev/null

        SESSION_DIR=\(q(sessionDir))
        QCOW2_HELPER=\(q(qcow2HelperPath))
        TARGET_UID=\(q("\(targetUid)"))
        export ASIWIN_QCOW2_HELPER="$QCOW2_HELPER"
        export PATH="/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"

        asiwin_expand_apfs_if_possible() {
          local store="$1"
          local lim_out cur_b max_b
          lim_out="$(/usr/sbin/diskutil apfs resizeContainer "$store" limits 2>/dev/null || true)"
          cur_b="$(printf '%s\\n' "$lim_out" | /usr/bin/awk '/Current Container size:/ {for(i=1;i<=NF;i++) if($i~/^\\([0-9]+$/){gsub(/\\(/,"",$i); print $i; exit}}')"
          max_b="$(printf '%s\\n' "$lim_out" | /usr/bin/awk '/Maximum \\(constrained/ {for(i=1;i<=NF;i++) if($i~/^\\([0-9]+$/){gsub(/\\(/,"",$i); print $i; exit}}')"
          if [[ -n "$cur_b" && -n "$max_b" && "$max_b" -gt $((cur_b + 16777216)) ]]; then
            /usr/sbin/diskutil apfs resizeContainer "$store" 0
          else
            echo "[APFS] Контейнер $store уже занимает всё смежное пространство (cur=${cur_b:-?}, max=${max_b:-?})."
            return 0
          fi
        }

        asiwin_safe_erase_slice() {
          local slice="$1"
          case "$slice" in
            disk0s1|disk0s2|disk0s3)
              echo "[SAFETY] ОТКАЗ: системный раздел $slice защищён."
              return 1
              ;;
          esac
          local info_txt part_type
          info_txt="$(/usr/sbin/diskutil info "$slice" 2>/dev/null || true)"
          part_type="$(printf '%s\\n' "$info_txt" | /usr/bin/awk -F':' '/Partition Type:/ {sub(/^[ \\t]+/, "", $2); print tolower($2); exit}')"
          case "$part_type" in
            *apfs*|*recovery*|*apple_boot*|*apple_hfs*|efi)
              echo "[SAFETY] ОТКАЗ: раздел $slice имеет защищённый тип '$part_type'."
              return 1
              ;;
          esac
          /usr/sbin/diskutil unmount force "$slice" >/dev/null 2>&1 || true
          /usr/sbin/diskutil eraseVolume free none "$slice"
        }

        asiwin_run_cancellable() {
          local killable="$1"
          local timeout_sec="$2"
          shift 2
          "$@" &
          local pid=$!
          local cancelled=0
          local timed_out=0
          local start_ts
          start_ts="$(/bin/date +%s)"
          while kill -0 "$pid" 2>/dev/null; do
            if [[ -f "$SESSION_DIR/cancel" && "$cancelled" -eq 0 ]]; then
              cancelled=1
              if [[ "$killable" -eq 1 ]]; then
                echo "[CANCEL] Остановка процесса pid=$pid..."
                /usr/bin/pkill -TERM -P "$pid" 2>/dev/null || true
                kill -TERM "$pid" 2>/dev/null || true
                sleep 1
                /usr/bin/pkill -KILL -P "$pid" 2>/dev/null || true
                kill -KILL "$pid" 2>/dev/null || true
              fi
            fi
            if [[ "$timeout_sec" -gt 0 && "$timed_out" -eq 0 ]]; then
              local now_ts
              now_ts="$(/bin/date +%s)"
              if [[ $((now_ts - start_ts)) -ge "$timeout_sec" ]]; then
                timed_out=1
                echo "[TIMEOUT] Превышен лимит ${timeout_sec}с — остановка pid=$pid..."
                /usr/bin/pkill -TERM -P "$pid" 2>/dev/null || true
                kill -TERM "$pid" 2>/dev/null || true
                sleep 1
                /usr/bin/pkill -KILL -P "$pid" 2>/dev/null || true
                kill -KILL "$pid" 2>/dev/null || true
              fi
            fi
            sleep 0.2
          done
          local rc=0
          wait "$pid" || rc=$?
          if [[ "$cancelled" -eq 1 ]]; then return 130; fi
          if [[ "$timed_out" -eq 1 ]]; then return 124; fi
          return "$rc"
        }

        touch "$SESSION_DIR/worker.ready"

        while [[ ! -f "$SESSION_DIR/stop" ]]; do
          if [[ -f "$SESSION_DIR/req.ready" ]]; then
            rm -f "$SESSION_DIR/req.ready"
            OP_NAME="" OP_STORE="" OP_SLICE="" OP_DISK="" OP_TARGET_BYTES=""
            OP_AFTER="" OP_FS="" OP_LABEL="" OP_SIZE="" OP_SRC="" OP_BUNDLE="" OP_BOOT="" OP_THIN_BYTES="" OP_TIMEOUT="0"
            # shellcheck disable=SC1091
            source "$SESSION_DIR/req.env"

            RC=0
            {
              case "$OP_NAME" in
                exec)
                  if [[ ! -f "$SESSION_DIR/exec_cmd.sh" ]]; then
                    echo "[ERR] Отсутствует файл команды exec_cmd.sh"
                    exit 2
                  fi
                  asiwin_run_cancellable 1 "${OP_TIMEOUT:-0}" /bin/bash "$SESSION_DIR/exec_cmd.sh"
                  ;;
                thin_snapshots)
                  echo "[OP] Освобождение локальных снимков Time Machine ($OP_THIN_BYTES байт)..."
                  /usr/bin/tmutil thinlocalsnapshots / "$OP_THIN_BYTES" 4
                  ;;
                erase_slice)
                  echo "[OP] Безопасное удаление раздела $OP_SLICE..."
                  asiwin_safe_erase_slice "$OP_SLICE"
                  ;;
                expand_apfs)
                  echo "[OP] Расширение APFS $OP_STORE..."
                  asiwin_expand_apfs_if_possible "$OP_STORE"
                  ;;
                resize_apfs)
                  echo "[OP] Сжатие APFS $OP_STORE до $OP_TARGET_BYTES байт..."
                  asiwin_run_cancellable 0 0 /usr/sbin/diskutil apfs resizeContainer "$OP_STORE" "$OP_TARGET_BYTES"
                  ;;
                add_partition)
                  echo "[OP] Создание раздела $OP_LABEL ($OP_FS, $OP_SIZE) после $OP_AFTER..."
                  asiwin_run_cancellable 0 0 /usr/sbin/diskutil addPartition "$OP_AFTER" "$OP_FS" "$OP_LABEL" "$OP_SIZE"
                  ;;
                deploy_qcow2)
                  if [[ ! -x "$QCOW2_HELPER" ]]; then
                    echo "[ERR] Встроенный asiwin-qcow2-raw не найден: $QCOW2_HELPER"
                    exit 1
                  fi
                  echo "[OP] Развёртывание QCOW2 -> /Volumes/WIN11 (встроенный asiwin-qcow2-raw)..."
                  asiwin_run_cancellable 1 0 "$QCOW2_HELPER" convert -p -f qcow2 -O raw "$OP_SRC" /Volumes/WIN11
                  ;;
                stage_bundle)
                  echo "[OP] Копирование прошивок, драйверов (10 WDK + AppleAgxWddm), Borealis UMDs/Vulkan ICD и загрузчика ASIBOOT0..."
                  /bin/mkdir -p /Volumes/ASIWIN_TMP/AsiWinStaging /Volumes/ASIWIN_TMP/AsiWinStaging/Tools /Volumes/WINESP/EFI/ASIWIN /Volumes/WINESP/m1n1
                  [[ -d "$OP_BUNDLE/firmware-pack" ]] && /bin/cp -R "$OP_BUNDLE/firmware-pack" /Volumes/ASIWIN_TMP/AsiWinStaging/Firmware
                  [[ -d "$OP_BUNDLE/wdk-signed" ]] && /bin/cp -R "$OP_BUNDLE/wdk-signed" /Volumes/ASIWIN_TMP/AsiWinStaging/Drivers
                  if [[ -d "$OP_BUNDLE/AppleAgxWddm" ]]; then
                    /bin/cp -R "$OP_BUNDLE/AppleAgxWddm" /Volumes/ASIWIN_TMP/AsiWinStaging/AppleAgxWddm
                  elif [[ -d "$OP_BUNDLE/wdk-signed/AppleAgxWddm" ]]; then
                    /bin/cp -R "$OP_BUNDLE/wdk-signed/AppleAgxWddm" /Volumes/ASIWIN_TMP/AsiWinStaging/AppleAgxWddm
                  fi
                  if [[ -d "$OP_BUNDLE/borealis-umd" ]]; then
                    /bin/cp -R "$OP_BUNDLE/borealis-umd" /Volumes/ASIWIN_TMP/AsiWinStaging/BorealisUMD
                  elif [[ -d "$OP_BUNDLE/BorealisUMD" ]]; then
                    /bin/cp -R "$OP_BUNDLE/BorealisUMD" /Volumes/ASIWIN_TMP/AsiWinStaging/BorealisUMD
                  elif [[ -d "$OP_BUNDLE/wdk-signed/BorealisUMD" ]]; then
                    /bin/cp -R "$OP_BUNDLE/wdk-signed/BorealisUMD" /Volumes/ASIWIN_TMP/AsiWinStaging/BorealisUMD
                  fi
                  [[ -d "$OP_BUNDLE/wdk-signed/AppleAgxVk" ]] && /bin/cp -R "$OP_BUNDLE/wdk-signed/AppleAgxVk" /Volumes/ASIWIN_TMP/AsiWinStaging/VulkanICD
                  [[ -f "$OP_BUNDLE/tools/harden_windows_update.ps1" ]] && /bin/cp "$OP_BUNDLE/tools/harden_windows_update.ps1" /Volumes/ASIWIN_TMP/AsiWinStaging/harden_windows_update.ps1
                  [[ -f "$OP_BUNDLE/tools/asiwin_diag.exe" ]] && /bin/cp "$OP_BUNDLE/tools/asiwin_diag.exe" /Volumes/ASIWIN_TMP/AsiWinStaging/Tools/asiwin_diag.exe
                  BOOT_NAME="$(basename "$OP_BOOT")"
                  /bin/cp "$OP_BOOT" "/Volumes/WINESP/EFI/ASIWIN/$BOOT_NAME"
                  /bin/cp "$OP_BOOT" "/Volumes/WINESP/m1n1/boot.bin"
                  /bin/cp "$OP_BOOT" "/Volumes/ASIWIN_TMP/AsiWinStaging/$BOOT_NAME"
                  /usr/bin/shasum -a 256 "/Volumes/WINESP/EFI/ASIWIN/$BOOT_NAME" "/Volumes/WINESP/m1n1/boot.bin"
                  ;;
                verify_install)
                  echo "[OP] Проверка GPT и разделов на $OP_DISK..."
                  /usr/sbin/diskutil list "$OP_DISK"
                  if [[ -d /Volumes/WINESP/EFI/ASIWIN ]]; then
                    /usr/bin/shasum -a 256 /Volumes/WINESP/EFI/ASIWIN/*.bin 2>/dev/null || true
                  fi
                  ;;
                rollback_all)
                  echo "[OP] Полный безопасный откат разделов AsiWin на $OP_DISK -> $OP_STORE..."
                  ALL_SLICES="$(/usr/sbin/diskutil list "$OP_DISK" | /usr/bin/awk '/disk[0-9]+s[0-9]+$/ {print $NF}')"
                  while IFS= read -r sl; do
                    [[ -z "$sl" || "$sl" == "$OP_STORE" ]] && continue
                    case "$sl" in disk0s1|disk0s2|disk0s3) continue ;; esac
                    INFO_TXT="$(/usr/sbin/diskutil info "$sl" 2>/dev/null || true)"
                    PT="$(printf '%s\\n' "$INFO_TXT" | /usr/bin/awk -F':' '/Partition Type:/ {sub(/^[ \\t]+/, "", $2); print tolower($2); exit}')"
                    VN="$(printf '%s\\n' "$INFO_TXT" | /usr/bin/awk -F':' '/Volume Name:/ {sub(/^[ \\t]+/, "", $2); print toupper($2); exit}')"
                    case "$PT" in *apfs*|*recovery*|*apple_boot*|*apple_hfs*|efi) continue ;; esac
                    if [[ "$VN" == "ASIWIN_TMP" || "$VN" == "WINESP" || "$VN" == "WIN11" || "$VN" == "NOT APPLICABLE (NO FILE SYSTEM)" || -z "$VN" ]]; then
                      asiwin_safe_erase_slice "$sl" || true
                    fi
                  done <<< "$ALL_SLICES"
                  asiwin_expand_apfs_if_possible "$OP_STORE"
                  ;;
                *)
                  echo "[ERR] Неизвестная операция: $OP_NAME"
                  exit 2
                  ;;
              esac
            } >> "$SESSION_DIR/resp.log" 2>&1 || RC=$?

            printf '%s\\n' "$RC" > "$SESSION_DIR/resp.done"
          fi
          sleep 0.2
        done
        exit 0
        """
    }

    // MARK: - Link-Local / Loopback HTTP Server (Port 18422, Bonjour _asiwin-usb._tcp)

    private func startListener() {
        do {
            let params = NWParameters.tcp
            params.allowLocalEndpointReuse = true
            let portObj = NWEndpoint.Port(rawValue: boundPort) ?? NWEndpoint.Port(rawValue: Self.defaultPort)!
            let l = try NWListener(using: params, on: portObj)
            l.service = NWListener.Service(name: Host.current().localizedName ?? "AsiWin-Mac", type: Self.bonjourType)

            l.stateUpdateHandler = { [weak self] st in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    switch st {
                    case .ready:
                        if let p = l.port?.rawValue { self.boundPort = p }
                        self.serverRunning = true
                        self.appendLog("INFO", "USB-C мост слушает порт \(self.boundPort) (только прямой USB-C / loopback).")
                    case .failed(let err):
                        self.serverRunning = false
                        self.lastError = "Ошибка USB-C моста: \(err.localizedDescription)"
                        self.appendLog("ERR", self.lastError ?? "")
                    default:
                        break
                    }
                }
            }

            l.newConnectionHandler = { [weak self] conn in
                self?.handleIncomingConnection(conn)
            }
            l.start(queue: listenerQueue)
            self.listener = l
        } catch {
            lastError = "Не удалось запустить USB-C сервер: \(error.localizedDescription)"
            appendLog("ERR", lastError ?? "")
        }
    }

    nonisolated private func handleIncomingConnection(_ conn: NWConnection) {
        conn.start(queue: listenerQueue)

        // Enforce link-local USB-C / loopback filter (plus opt-in RFC1918 LAN when user explicitly enables it)
        var remoteHost = ""
        if case .hostPort(let host, _) = conn.endpoint {
            remoteHost = "\(host)"
        }
        let isLinkLocal = UsbSetupValidator.isLinkLocalOrLoopbackHost(remoteHost)
        let allowLAN = allowLocalNetworkLock.withLock { $0 }
        let isAllowedLAN = allowLAN && UsbSetupValidator.isPrivateLANHost(remoteHost)
        guard isLinkLocal || isAllowedLAN else {
            let resp = "HTTP/1.1 403 Forbidden\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n{\"ok\":false,\"error\":\"Direct USB-C link-local or loopback only (enable Wi-Fi fallback in AsiWin USB Setup window if needed)\"}"
            conn.send(content: Data(resp.utf8), completion: .contentProcessed { _ in conn.cancel() })
            return
        }

        receiveHTTPRequest(conn: conn, remoteHost: remoteHost, isLinkLocal: isLinkLocal, buffer: Data())
    }

    private struct HTTPWireResponse: Sendable {
        let statusCode: Int
        let statusText: String
        let contentType: String
        let extraHeaders: [(String, String)]
        let body: Data

        static func json(_ code: Int, _ text: String, _ data: Data) -> HTTPWireResponse {
            HTTPWireResponse(statusCode: code, statusText: text, contentType: "application/json; charset=utf-8", extraHeaders: [], body: data)
        }
    }

    nonisolated private func receiveHTTPRequest(conn: NWConnection, remoteHost: String, isLinkLocal: Bool, buffer: Data) {
        conn.receive(minimumIncompleteLength: 1, maximumLength: 262_144) { [weak self] data, _, isComplete, error in
            guard let self else { conn.cancel(); return }
            var acc = buffer
            if let data, !data.isEmpty {
                acc.append(data)
            }
            if error != nil {
                conn.cancel()
                return
            }

            if let headerEnd = acc.range(of: Data("\r\n\r\n".utf8)) {
                let headerData = acc[..<headerEnd.lowerBound]
                let bodyStart = headerEnd.upperBound
                let headerText = String(decoding: headerData, as: UTF8.self)
                let lines = headerText.components(separatedBy: "\r\n")
                var contentLength = 0
                for line in lines.dropFirst() {
                    if let colon = line.firstIndex(of: ":") {
                        let k = line[..<colon].trimmingCharacters(in: .whitespaces).lowercased()
                        if k == "content-length", let n = Int(line[line.index(after: colon)...].trimmingCharacters(in: .whitespaces)) {
                            contentLength = max(0, n)
                        }
                    }
                }
                let availableBody = acc.count - bodyStart
                if availableBody >= contentLength || isComplete {
                    let body = Data(acc[bodyStart..<min(acc.count, bodyStart + contentLength)])
                    Task {
                        let res = await self.routeRequest(headerLines: lines, body: body, remoteHost: remoteHost, isLinkLocal: isLinkLocal)
                        var head = "HTTP/1.1 \(res.statusCode) \(res.statusText)\r\n"
                        head += "Content-Type: \(res.contentType)\r\n"
                        head += "Content-Length: \(res.body.count)\r\n"
                        for (hk, hv) in res.extraHeaders {
                            head += "\(hk): \(hv)\r\n"
                        }
                        head += "Connection: close\r\n\r\n"
                        var wire = Data(head.utf8)
                        wire.append(res.body)
                        conn.send(content: wire, completion: .contentProcessed { _ in conn.cancel() })
                    }
                    return
                }
            }

            if isComplete || acc.count > 128 * 1024 * 1024 {
                conn.cancel()
                return
            }
            self.receiveHTTPRequest(conn: conn, remoteHost: remoteHost, isLinkLocal: isLinkLocal, buffer: acc)
        }
    }

    nonisolated private func encodeJSON<T: Encodable>(_ value: T) -> Data {
        let enc = JSONEncoder()
        enc.dateEncodingStrategy = .iso8601
        return (try? enc.encode(value)) ?? Data("{\"ok\":false}".utf8)
    }

    nonisolated private func routeRequest(headerLines: [String], body: Data, remoteHost: String, isLinkLocal: Bool) async -> HTTPWireResponse {
        guard let reqLine = headerLines.first else {
            return .json(400, "Bad Request", Data("{\"ok\":false,\"error\":\"Empty request\"}".utf8))
        }
        let tokens = reqLine.split(separator: " ")
        guard tokens.count >= 2 else {
            return .json(400, "Bad Request", Data("{\"ok\":false,\"error\":\"Malformed request line\"}".utf8))
        }
        let method = String(tokens[0]).uppercased()
        let rawTarget = String(tokens[1])
        let comps = URLComponents(string: "http://localhost\(rawTarget)")
        let path = comps?.path ?? rawTarget
        let queryItems = comps?.queryItems ?? []

        var headers: [String: String] = [:]
        for line in headerLines.dropFirst() {
            if let c = line.firstIndex(of: ":") {
                let k = line[..<c].trimmingCharacters(in: .whitespaces).lowercased()
                let v = line[line.index(after: c)...].trimmingCharacters(in: .whitespaces)
                headers[k] = v
            }
        }

        if method == "GET" && path == "/health" {
            let providedCode = (headers["x-asiwin-code"] ?? queryItems.first(where: { $0.name == "code" })?.value ?? "")
                .trimmingCharacters(in: .whitespacesAndNewlines)
                .uppercased()
            let health = await MainActor.run { () -> UsbSetupHealthResponse in
                let codeMatched = !isLinkLocal && !providedCode.isEmpty && providedCode == self.pairingShortCode
                let revealToken = isLinkLocal || codeMatched
                return UsbSetupHealthResponse(
                    ok: true,
                    app: "AsiWinUsbSetup",
                    version: "1.1.0",
                    model: self.modelIdentifier,
                    serial: self.serialNumber,
                    socId: self.socId,
                    port: self.boundPort,
                    adminAuthorized: self.adminAuthorized,
                    busy: self.busy,
                    activeOp: self.activeOp,
                    progress: self.progress,
                    bridgeIPv4: self.bridgeIPv4,
                    lanIPv4: self.allowLocalNetwork ? self.lanIPv4 : nil,
                    allowLocalNetwork: self.allowLocalNetwork,
                    requiresCode: !revealToken,
                    execEnabled: true,
                    token: revealToken ? self.sessionToken : ""
                )
            }
            return .json(200, "OK", encodeJSON(health))
        }

        // Token check for all other endpoints
        let provided = headers["x-asiwin-token"] ?? queryItems.first(where: { $0.name == "token" })?.value ?? ""
        let expected = await MainActor.run { self.sessionToken }
        guard !expected.isEmpty && provided == expected else {
            return .json(401, "Unauthorized", Data("{\"ok\":false,\"error\":\"Invalid or missing X-AsiWin-Token\"}".utf8))
        }

        switch (method, path) {
        case ("GET", "/status"):
            let st = await MainActor.run {
                UsbSetupStatusResponse(
                    ok: true,
                    adminAuthorized: self.adminAuthorized,
                    busy: self.busy,
                    activeOp: self.activeOp,
                    progress: self.progress,
                    lastExitCode: self.lastExitCode,
                    lastError: self.lastError,
                    logCount: self.logs.count,
                    bridgeIPv4: self.bridgeIPv4
                )
            }
            return .json(200, "OK", encodeJSON(st))

        case ("GET", "/logs"):
            let since = Int(queryItems.first(where: { $0.name == "since" })?.value ?? "0") ?? 0
            let resp = await MainActor.run { () -> UsbSetupLogsResponse in
                let slice = since < self.logs.count ? Array(self.logs[max(0, since)...]) : []
                return UsbSetupLogsResponse(nextIndex: self.logs.count, lines: slice)
            }
            return .json(200, "OK", encodeJSON(resp))

        case ("GET", "/diag"):
            let diag = await Task.detached(priority: .userInitiated) {
                let hw = HardwareInspector.captureSnapshot()
                let dl = HardwareInspector.runReadOnlyCommand("/usr/sbin/diskutil", arguments: ["list"], timeoutSeconds: 8.0).stdout
                let apfs = HardwareInspector.runReadOnlyCommand("/usr/sbin/diskutil", arguments: ["apfs", "list"], timeoutSeconds: 8.0).stdout
                var limitsByStore: [String: String] = [:]
                for c in hw.eligibleContainers {
                    let lim = HardwareInspector.runReadOnlyCommand("/usr/sbin/diskutil", arguments: ["apfs", "resizeContainer", c.apfsPhysicalStore, "limits"], timeoutSeconds: 8.0)
                    limitsByStore[c.apfsPhysicalStore] = lim.stdout + (lim.stderr.isEmpty ? "" : "\nSTDERR: " + lim.stderr)
                }
                let tm = HardwareInspector.runReadOnlyCommand("/usr/bin/tmutil", arguments: ["listlocalsnapshots", "/"], timeoutSeconds: 5.0).stdout
                let df = HardwareInspector.runReadOnlyCommand("/bin/df", arguments: ["-h"], timeoutSeconds: 5.0).stdout
                let vols = HardwareInspector.runReadOnlyCommand("/bin/ls", arguments: ["-la", "/Volumes"], timeoutSeconds: 5.0).stdout
                let lastLogPath = FileManager.default.homeDirectoryForCurrentUser
                    .appendingPathComponent("Library/Logs/AsiWinInstaller/last-live-install.log")
                let lastLog: String? = (try? String(contentsOf: lastLogPath, encoding: .utf8)).map { String($0.suffix(16_384)) }
                let assets = ImageInspector.discoverAssets(hardware: hw)
                let imgs = ImageInspector.discoverImages(repoRoot: assets.repoRoot, wimlibPath: hw.wimlibPath)
                return UsbSetupDiagResponse(
                    capturedAt: Date(),
                    hardware: hw,
                    diskutilList: dl,
                    diskutilApfsList: apfs,
                    apfsLimitsByStore: limitsByStore,
                    tmSnapshots: tm,
                    dfOutput: df,
                    volumesList: vols,
                    lastLiveInstallLog: lastLog,
                    bundledQcow2Helper: hw.qemuImgPath,
                    discoveredImages: imgs,
                    assets: assets
                )
            }.value
            return .json(200, "OK", encodeJSON(diag))

        case ("POST", "/exec"):
            guard let req = try? JSONDecoder().decode(UsbSetupExecRequest.self, from: body) else {
                return .json(400, "Bad Request", Data("{\"ok\":false,\"error\":\"Invalid JSON for /exec\"}".utf8))
            }
            let resp = await MainActor.run { self.dispatchExec(req) }
            return .json(resp.ok ? 200 : 400, resp.ok ? "OK" : "Bad Request", encodeJSON(resp))

        case ("GET", "/job"):
            guard let idStr = queryItems.first(where: { $0.name == "id" })?.value, let jobId = Int(idStr) else {
                return .json(400, "Bad Request", Data("{\"ok\":false,\"error\":\"Missing numeric id\"}".utf8))
            }
            let offset = Int(queryItems.first(where: { $0.name == "offset" })?.value ?? "0") ?? 0
            let snap = await MainActor.run { self.jobSnapshot(id: jobId, offset: offset) }
            guard let snap else {
                return .json(404, "Not Found", Data("{\"ok\":false,\"error\":\"Job not found\"}".utf8))
            }
            return .json(200, "OK", encodeJSON(snap))

        case ("GET", "/jobs"):
            let list = await MainActor.run { self.jobList() }
            return .json(200, "OK", encodeJSON(list))

        case ("POST", "/op"):
            guard let req = try? JSONDecoder().decode(UsbSetupOpRequest.self, from: body) else {
                return .json(400, "Bad Request", Data("{\"ok\":false,\"error\":\"Invalid JSON for /op\"}".utf8))
            }
            let resp = await MainActor.run { self.dispatchOperation(req) }
            return .json(resp.ok ? 200 : 400, resp.ok ? "OK" : "Bad Request", encodeJSON(resp))

        case ("POST", "/cancel"):
            let jobId = queryItems.first(where: { $0.name == "id" })?.value.flatMap(Int.init)
            await MainActor.run { self.cancelJob(id: jobId) }
            return .json(200, "OK", Data("{\"ok\":true,\"cancelled\":true}".utf8))

        case ("GET", "/download"):
            guard let rawPath = queryItems.first(where: { $0.name == "path" })?.value,
                  !rawPath.isEmpty, rawPath.hasPrefix("/"), !rawPath.contains("\0") else {
                return .json(400, "Bad Request", Data("{\"ok\":false,\"error\":\"Invalid or missing absolute path\"}".utf8))
            }
            let fileURL = URL(fileURLWithPath: rawPath)
            guard FileManager.default.fileExists(atPath: fileURL.path) else {
                return .json(404, "Not Found", Data("{\"ok\":false,\"error\":\"File not found\"}".utf8))
            }
            do {
                let attrs = try FileManager.default.attributesOfItem(atPath: fileURL.path)
                let size = (attrs[.size] as? NSNumber)?.intValue ?? 0
                guard size <= 64 * 1024 * 1024 else {
                    return .json(413, "Payload Too Large", Data("{\"ok\":false,\"error\":\"File exceeds 64 MiB download limit\"}".utf8))
                }
                let data = try Data(contentsOf: fileURL)
                let sha = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
                await MainActor.run { self.appendLog("INFO", "Отправлен файл по USB-C: \(fileURL.path) (\(data.count) Б)") }
                return HTTPWireResponse(
                    statusCode: 200,
                    statusText: "OK",
                    contentType: "application/octet-stream",
                    extraHeaders: [("X-AsiWin-SHA256", sha), ("X-AsiWin-Bytes", "\(data.count)")],
                    body: data
                )
            } catch {
                return .json(500, "Internal Server Error", encodeJSON(["ok": "false", "error": error.localizedDescription]))
            }

        case ("POST", "/upload"):
            let dstURL: URL
            if let absPath = queryItems.first(where: { $0.name == "path" })?.value, !absPath.isEmpty {
                guard absPath.hasPrefix("/"), !absPath.contains("\0") else {
                    return .json(400, "Bad Request", encodeJSON(UsbSetupUploadResponse(ok: false, path: nil, bytes: nil, sha256: nil, error: "Invalid absolute path")))
                }
                dstURL = URL(fileURLWithPath: absPath)
            } else {
                let dest = (queryItems.first(where: { $0.name == "dest" })?.value ?? "").uppercased()
                let rel = queryItems.first(where: { $0.name == "relpath" })?.value ?? ""
                let baseDir: String
                switch dest {
                case "WINESP": baseDir = "/Volumes/WINESP"
                case "ASIWIN_TMP": baseDir = "/Volumes/ASIWIN_TMP"
                case "TMP_STAGE": baseDir = "/tmp/asiwin-usb-stage"
                default:
                    return .json(400, "Bad Request", encodeJSON(UsbSetupUploadResponse(ok: false, path: nil, bytes: nil, sha256: nil, error: "Provide ?path=/abs/path OR ?dest=WINESP|ASIWIN_TMP|TMP_STAGE&relpath=...")))
                }
                guard !rel.isEmpty, !rel.hasPrefix("/"), !rel.contains(".."), !rel.contains("\0") else {
                    return .json(400, "Bad Request", encodeJSON(UsbSetupUploadResponse(ok: false, path: nil, bytes: nil, sha256: nil, error: "Invalid relpath")))
                }
                dstURL = URL(fileURLWithPath: baseDir, isDirectory: true).appendingPathComponent(rel)
            }
            do {
                try FileManager.default.createDirectory(at: dstURL.deletingLastPathComponent(), withIntermediateDirectories: true)
                try body.write(to: dstURL, options: .atomic)
                let sha = SHA256.hash(data: body).map { String(format: "%02x", $0) }.joined()
                await MainActor.run { self.appendLog("INFO", "Получен файл по USB-C: \(dstURL.path) (\(body.count) Б)") }
                return .json(200, "OK", encodeJSON(UsbSetupUploadResponse(ok: true, path: dstURL.path, bytes: body.count, sha256: sha, error: nil)))
            } catch {
                return .json(500, "Internal Server Error", encodeJSON(UsbSetupUploadResponse(ok: false, path: nil, bytes: nil, sha256: nil, error: error.localizedDescription)))
            }

        default:
            return .json(404, "Not Found", Data("{\"ok\":false,\"error\":\"Not found\"}".utf8))
        }
    }
}
