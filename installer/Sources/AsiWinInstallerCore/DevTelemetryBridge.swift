import Darwin
import Foundation
import Network

// MARK: - Bridge Wire DTOs

public struct BridgeEndpointMetadata: Codable, Equatable, Sendable {
    public let port: UInt16
    public let token: String
    public let pid: Int32
    public let startedAt: Date
    public let bonjourType: String
    public let bonjourName: String
    public let hostName: String
    public let ndjsonPath: String

    public init(
        port: UInt16,
        token: String,
        pid: Int32,
        startedAt: Date,
        bonjourType: String,
        bonjourName: String,
        hostName: String,
        ndjsonPath: String
    ) {
        self.port = port
        self.token = token
        self.pid = pid
        self.startedAt = startedAt
        self.bonjourType = bonjourType
        self.bonjourName = bonjourName
        self.hostName = hostName
        self.ndjsonPath = ndjsonPath
    }
}

public struct BridgeHealthResponse: Codable, Equatable, Sendable {
    public let ok: Bool
    public let app: String
    public let version: String
    public let model: String?
    public let port: UInt16
    public let isInstalling: Bool
    public let overallProgress: Double
    public let requiresToken: Bool
    public let token: String?
}

public struct BridgeStatusSnapshot: Codable, Sendable {
    public let hardware: HardwareSnapshot?
    public let availableContainers: [DiskContainerInfo]
    public let selectedContainerId: String?
    public let detectedStagingPartition: StagingPartitionInfo?
    public let assets: AssetInventory?
    public let discoveredImages: [WindowsImageInfo]
    public let selectedImage: WindowsImageInfo?
    public let options: InstallOptions
    public let bootProfile: BootSecurityProfile
    public let winFlagsHex: String
    public let el2FlagsHex: String
    public let windowsSetupConfig: WindowsSetupConfig
    public let accountValidationErrors: [AccountValidationError]
    public let partitionPlan: PartitionPlan?
    public let preflightChecks: [PreflightCheckResult]
    public let stageStates: [StageProgressState]
    public let activeStage: PipelineStage?
    public let overallProgress: Double
    public let isScanning: Bool
    public let isInstalling: Bool
    public let installFinished: Bool
    public let installSucceeded: Bool
    public let canStartInstall: Bool
    public let hasPreflightBlockers: Bool
    public let statusHeadline: String
    public let lastErrorMessage: String?
    public let traceCount: Int
    public let recoveryBootCommand: String
    public let rollbackGuidance: [String]
}

public struct BridgePlannedCommandDTO: Codable, Equatable, Sendable {
    public let id: UUID
    public let stage: PipelineStage
    public let description: String
    public let executable: String
    public let arguments: [String]
    public let requiresRoot: Bool
    public let destructive: Bool
    public let renderedCommandLine: String

    public init(from command: PlannedCommand) {
        self.id = command.id
        self.stage = command.stage
        self.description = command.description
        self.executable = command.executable
        self.arguments = command.arguments
        self.requiresRoot = command.requiresRoot
        self.destructive = command.destructive
        self.renderedCommandLine = command.renderedCommandLine
    }
}

public struct BridgeEventsResponse: Codable, Sendable {
    public let nextIndex: Int
    public let entries: [TraceEntry]
}

public struct BridgeCommandRequest: Codable, Sendable {
    public let action: String
    public let value: Double?
    public let path: String?
    public let mode: String?
    public let confirm: String?
    public let directory: String?
    public let bootProfile: String?
    public let whqlSigned: Bool?
    public let provisionEl2Vault: Bool?
    public let username: String?
    public let displayName: String?
    public let computerName: String?
    public let locale: String?
    public let keyboardLayouts: [String]?
    public let timezone: String?
    public let bitLockerPolicy: String?
    public let password: String?
    public let passwordConfirmation: String?
    public let enableTPM2: Bool?
    public let enablePowerMMIO: Bool?
    public let enableAudioMMIO: Bool?
    public let enableCameraMMIO: Bool?
    public let enableExtDPPort1: Bool?
    public let enableHardwareTSO: Bool?
    public let enableModernStandbyS0ix: Bool?
}

public struct BridgeCommandResponse: Codable, Sendable {
    public let ok: Bool
    public let action: String
    public let message: String?
    public let error: String?
    public let statusHeadline: String?
    public let mode: String?
    public let bootProfile: String?
    public let winFlagsHex: String?
    public let windowsSizeGiB: Double?
    public let el2FlagsHex: String?
    public let accountValidationErrors: [AccountValidationError]?
    public let exportedPath: String?
    public let logPath: String?
    public let started: Bool?
    public let isInstalling: Bool?

    public init(
        ok: Bool,
        action: String,
        message: String? = nil,
        error: String? = nil,
        statusHeadline: String? = nil,
        mode: String? = nil,
        bootProfile: String? = nil,
        winFlagsHex: String? = nil,
        windowsSizeGiB: Double? = nil,
        el2FlagsHex: String? = nil,
        accountValidationErrors: [AccountValidationError]? = nil,
        exportedPath: String? = nil,
        logPath: String? = nil,
        started: Bool? = nil,
        isInstalling: Bool? = nil
    ) {
        self.ok = ok
        self.action = action
        self.message = message
        self.error = error
        self.statusHeadline = statusHeadline
        self.mode = mode
        self.bootProfile = bootProfile
        self.winFlagsHex = winFlagsHex
        self.windowsSizeGiB = windowsSizeGiB
        self.el2FlagsHex = el2FlagsHex
        self.accountValidationErrors = accountValidationErrors
        self.exportedPath = exportedPath
        self.logPath = logPath
        self.started = started
        self.isInstalling = isInstalling
    }
}

private struct BridgeErrorResponse: Codable, Sendable {
    let ok: Bool
    let error: String
}

// MARK: - Lightweight HTTP/1.1 Parser

private struct ParsedHTTPRequest: Sendable {
    let method: String
    let path: String
    let queryItems: [String: String]
    let headers: [String: String]
    let body: Data
}

private enum HTTPParseResult {
    case incomplete
    case complete(ParsedHTTPRequest)
    case invalid(String)
}

private enum HTTPParser {
    private static let headerDelimiter = Data("\r\n\r\n".utf8)
    private static let maxHeaderBytes = 64 * 1024
    private static let maxBodyBytes = 1_048_576

    static func parse(buffer: Data) -> HTTPParseResult {
        guard let delimiterRange = buffer.range(of: headerDelimiter) else {
            if buffer.count > maxHeaderBytes {
                return .invalid("HTTP headers exceed maximum size")
            }
            return .incomplete
        }

        let headerData = buffer.subdata(in: buffer.startIndex..<delimiterRange.lowerBound)
        guard let headerString = String(data: headerData, encoding: .utf8) else {
            return .invalid("Invalid UTF-8 in HTTP headers")
        }

        let lines = headerString.components(separatedBy: "\r\n")
        guard let requestLine = lines.first, !requestLine.isEmpty else {
            return .invalid("Missing HTTP request line")
        }

        let parts = requestLine.split(separator: " ", omittingEmptySubsequences: true)
        guard parts.count >= 2 else {
            return .invalid("Malformed HTTP request line")
        }

        let method = String(parts[0]).uppercased()
        let rawTarget = String(parts[1])

        var headers: [String: String] = [:]
        for line in lines.dropFirst() where !line.isEmpty {
            guard let colonIdx = line.firstIndex(of: ":") else { continue }
            let key = line[..<colonIdx].trimmingCharacters(in: .whitespaces).lowercased()
            let value = line[line.index(after: colonIdx)...].trimmingCharacters(in: .whitespaces)
            headers[key] = value
        }

        var contentLength = 0
        if let rawLen = headers["content-length"] {
            guard let parsed = Int(rawLen), parsed >= 0 else {
                return .invalid("Invalid Content-Length header")
            }
            if parsed > maxBodyBytes {
                return .invalid("Request body exceeds maximum size")
            }
            contentLength = parsed
        }

        let bodyStart = delimiterRange.upperBound
        let availableBody = buffer.count - buffer.distance(from: buffer.startIndex, to: bodyStart)
        if availableBody < contentLength {
            return .incomplete
        }

        let bodyEnd = buffer.index(bodyStart, offsetBy: contentLength)
        let body = buffer.subdata(in: bodyStart..<bodyEnd)

        var path = rawTarget
        var queryItems: [String: String] = [:]
        if let components = URLComponents(string: "http://localhost" + rawTarget) {
            path = components.path.isEmpty ? "/" : components.path
            for item in components.queryItems ?? [] {
                queryItems[item.name] = item.value ?? ""
            }
        } else if let qIdx = rawTarget.firstIndex(of: "?") {
            path = String(rawTarget[..<qIdx])
        }

        return .complete(
            ParsedHTTPRequest(
                method: method,
                path: path,
                queryItems: queryItems,
                headers: headers,
                body: body
            )
        )
    }

    static func serializeResponse(statusCode: Int, reason: String, body: Data) -> Data {
        var header = "HTTP/1.1 \(statusCode) \(reason)\r\n"
        header += "Content-Type: application/json; charset=utf-8\r\n"
        header += "Content-Length: \(body.count)\r\n"
        header += "Cache-Control: no-store\r\n"
        header += "Connection: close\r\n"
        header += "\r\n"
        var response = Data(header.utf8)
        response.append(body)
        return response
    }
}

// MARK: - DevTelemetryBridge

/// Native macOS USB-C / loopback HTTP+JSON telemetry and remote-control bridge
/// powered by Apple's `Network` framework (`NWListener`, Bonjour `_asiwin-dev._tcp`)
/// plus live single-line NDJSON trace streaming.
public final class DevTelemetryBridge: @unchecked Sendable {
    public static let defaultPort: UInt16 = 18421
    public static let bonjourServiceType = "_asiwin-dev._tcp"
    public static let protocolVersion = "1.0.0-dev"

    public let preferredPort: UInt16
    public let enableBonjour: Bool
    public let logsDirectory: URL
    public let sessionToken: String
    public let hostName: String
    public let bonjourName: String

    public var ndjsonFileURL: URL {
        logsDirectory.appendingPathComponent("live-telemetry.ndjson")
    }

    public var endpointMetadataURL: URL {
        logsDirectory.appendingPathComponent("bridge-endpoint.json")
    }

    private weak var controller: InstallerController?
    private let networkQueue = DispatchQueue(label: "com.asiwin.installer.bridge.net", qos: .userInitiated)
    private let ioQueue = DispatchQueue(label: "com.asiwin.installer.bridge.io", qos: .utility)
    private let stateLock = NSLock()

    private var listener: NWListener?
    private var activeConnections: [ObjectIdentifier: NWConnection] = [:]
    private var _isRunning: Bool = false
    private var _boundPort: UInt16? = nil
    private var _startedAt: Date? = nil
    private var _didFallbackToEphemeral: Bool = false
    private var _stopped: Bool = true
    private var _traceSinkId: UUID? = nil
    private var _onStateChange: (@Sendable (Bool, UInt16?) -> Void)? = nil

    public var isRunning: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _isRunning
    }

    public var boundPort: UInt16? {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _boundPort
    }

    public var onStateChange: (@Sendable (Bool, UInt16?) -> Void)? {
        get {
            stateLock.lock()
            defer { stateLock.unlock() }
            return _onStateChange
        }
        set {
            stateLock.lock()
            _onStateChange = newValue
            stateLock.unlock()
        }
    }

    public init(
        controller: InstallerController,
        preferredPort: UInt16 = DevTelemetryBridge.defaultPort,
        enableBonjour: Bool = true,
        logsDirectory: URL? = nil,
        token: String? = nil
    ) {
        self.controller = controller
        self.preferredPort = preferredPort
        self.enableBonjour = enableBonjour

        if let customDir = logsDirectory {
            self.logsDirectory = customDir
        } else {
            self.logsDirectory = FileManager.default.homeDirectoryForCurrentUser
                .appendingPathComponent("Library/Logs/AsiWinInstaller", isDirectory: true)
        }

        let envToken = ProcessInfo.processInfo.environment["ASIWIN_BRIDGE_TOKEN"]?.trimmingCharacters(in: .whitespacesAndNewlines)
        if let explicitToken = token, !explicitToken.isEmpty {
            self.sessionToken = explicitToken
        } else if let envToken, !envToken.isEmpty {
            self.sessionToken = envToken
        } else {
            self.sessionToken = Self.generateSessionToken()
        }

        let rawHost = ProcessInfo.processInfo.hostName
        let strippedHost = rawHost.hasSuffix(".local")
            ? String(rawHost.dropLast(".local".count))
            : rawHost
        let cleanHost = strippedHost.isEmpty ? "Mac" : strippedHost
        self.hostName = cleanHost

        let prefixed = "AsiWin-\(cleanHost)"
        self.bonjourName = String(prefixed.prefix(60))
    }

    deinit {
        stop()
    }

    // MARK: - Lifecycle

    public func start() {
        stateLock.lock()
        if !_stopped && listener != nil {
            stateLock.unlock()
            return
        }
        _stopped = false
        _didFallbackToEphemeral = false
        _startedAt = Date()
        stateLock.unlock()

        ensureLogsDirectoryExists()
        attachTraceSinkIfNeeded()
        startListener(port: preferredPort)
    }

    public func stop() {
        stateLock.lock()
        if _stopped && listener == nil && activeConnections.isEmpty {
            stateLock.unlock()
            return
        }
        _stopped = true
        let currentListener = listener
        listener = nil
        let connections = Array(activeConnections.values)
        activeConnections.removeAll()
        let wasRunning = _isRunning
        let previousPort = _boundPort
        _isRunning = false
        _boundPort = nil
        let sinkId = _traceSinkId
        _traceSinkId = nil
        let callback = _onStateChange
        stateLock.unlock()

        currentListener?.stateUpdateHandler = nil
        currentListener?.newConnectionHandler = nil
        currentListener?.cancel()

        for conn in connections {
            conn.stateUpdateHandler = nil
            conn.cancel()
        }

        if let sinkId {
            controller?.removeTraceSink(sinkId)
        }

        if let previousPort {
            cleanupEndpointMetadataIfOwned(port: previousPort)
        }
        flushNDJSON()

        if wasRunning {
            callback?(false, nil)
        }
    }

    /// Waits until all queued NDJSON telemetry writes have been flushed to disk.
    public func flushNDJSON() {
        ioQueue.sync {}
    }

    /// Appends a single `TraceEntry` as compact NDJSON to `live-telemetry.ndjson`.
    public func recordTraceEntry(_ entry: TraceEntry) {
        let targetURL = ndjsonFileURL
        let dirURL = logsDirectory
        ioQueue.async {
            do {
                try FileManager.default.createDirectory(at: dirURL, withIntermediateDirectories: true)
                let encoder = JSONEncoder()
                encoder.dateEncodingStrategy = .iso8601
                var payload = try encoder.encode(entry)
                payload.append(0x0A) // '\n'
                Self.appendBytes(payload, to: targetURL)
            } catch {
                // Telemetry sink must never crash or interfere with the installer pipeline.
            }
        }
    }

    // MARK: - Listener Setup

    private func startListener(port: UInt16) {
        let params = NWParameters.tcp
        params.allowLocalEndpointReuse = true

        let newListener: NWListener
        do {
            if port == 0 {
                newListener = try NWListener(using: params)
            } else if let nwPort = NWEndpoint.Port(rawValue: port) {
                newListener = try NWListener(using: params, on: nwPort)
            } else {
                newListener = try NWListener(using: params)
            }
        } catch {
            if port != 0 {
                stateLock.lock()
                let canFallback = !_stopped && !_didFallbackToEphemeral
                _didFallbackToEphemeral = true
                stateLock.unlock()
                if canFallback {
                    startListener(port: 0)
                    return
                }
            }
            notifyStateChange(running: false, port: nil)
            return
        }

        if enableBonjour {
            newListener.service = NWListener.Service(name: bonjourName, type: Self.bonjourServiceType)
        }

        stateLock.lock()
        if _stopped {
            stateLock.unlock()
            newListener.cancel()
            return
        }
        listener = newListener
        stateLock.unlock()

        newListener.stateUpdateHandler = { [weak self] state in
            self?.handleListenerState(state, listener: newListener, requestedPort: port)
        }
        newListener.newConnectionHandler = { [weak self] connection in
            self?.acceptConnection(connection)
        }
        newListener.start(queue: networkQueue)
    }

    private func handleListenerState(_ state: NWListener.State, listener activeListener: NWListener, requestedPort: UInt16) {
        switch state {
        case .ready:
            guard let actualPort = activeListener.port?.rawValue, actualPort > 0 else { return }
            stateLock.lock()
            guard !_stopped, listener === activeListener else {
                stateLock.unlock()
                return
            }
            _isRunning = true
            _boundPort = actualPort
            let startedAt = _startedAt ?? Date()
            stateLock.unlock()

            writeEndpointMetadata(port: actualPort, startedAt: startedAt)
            notifyStateChange(running: true, port: actualPort)

        case .failed:
            stateLock.lock()
            guard !_stopped, listener === activeListener else {
                stateLock.unlock()
                return
            }
            listener = nil
            _isRunning = false
            _boundPort = nil
            let shouldFallback = (requestedPort != 0) && !_didFallbackToEphemeral
            if shouldFallback {
                _didFallbackToEphemeral = true
            }
            stateLock.unlock()

            activeListener.stateUpdateHandler = nil
            activeListener.newConnectionHandler = nil
            activeListener.cancel()

            if shouldFallback {
                startListener(port: 0)
            } else {
                notifyStateChange(running: false, port: nil)
            }

        case .cancelled:
            stateLock.lock()
            if listener === activeListener {
                listener = nil
                _isRunning = false
                _boundPort = nil
            }
            stateLock.unlock()

        default:
            break
        }
    }

    private func notifyStateChange(running: Bool, port: UInt16?) {
        stateLock.lock()
        let callback = _onStateChange
        stateLock.unlock()
        callback?(running, port)
    }

    private func attachTraceSinkIfNeeded() {
        stateLock.lock()
        if _traceSinkId != nil {
            stateLock.unlock()
            return
        }
        stateLock.unlock()

        guard let ctrl = controller else { return }
        let id = ctrl.addTraceSink { [weak self] entry in
            self?.recordTraceEntry(entry)
        }

        stateLock.lock()
        if _stopped {
            stateLock.unlock()
            ctrl.removeTraceSink(id)
        } else {
            _traceSinkId = id
            stateLock.unlock()
        }
    }

    // MARK: - Connection & HTTP Handling

    private func acceptConnection(_ connection: NWConnection) {
        let key = ObjectIdentifier(connection)
        stateLock.lock()
        if _stopped {
            stateLock.unlock()
            connection.cancel()
            return
        }
        activeConnections[key] = connection
        stateLock.unlock()

        connection.stateUpdateHandler = { [weak self] state in
            switch state {
            case .ready:
                self?.receiveLoop(on: connection, buffer: Data())
            case .failed, .cancelled:
                self?.removeConnection(connection)
            default:
                break
            }
        }
        connection.start(queue: networkQueue)
    }

    private func removeConnection(_ connection: NWConnection) {
        let key = ObjectIdentifier(connection)
        stateLock.lock()
        activeConnections.removeValue(forKey: key)
        stateLock.unlock()
    }

    private func receiveLoop(on connection: NWConnection, buffer: Data) {
        connection.receive(minimumIncompleteLength: 1, maximumLength: 65_536) { [weak self] data, _, isComplete, error in
            guard let self else {
                connection.cancel()
                return
            }

            if error != nil {
                self.closeConnection(connection)
                return
            }

            var accumulated = buffer
            if let data, !data.isEmpty {
                accumulated.append(data)
            }

            switch HTTPParser.parse(buffer: accumulated) {
            case .complete(let request):
                let peer = Self.classifyPeer(endpoint: connection.endpoint)
                Task { [weak self] in
                    guard let self else {
                        connection.cancel()
                        return
                    }
                    let (statusCode, reason, responseBody) = await self.route(request: request, peer: peer)
                    let raw = HTTPParser.serializeResponse(statusCode: statusCode, reason: reason, body: responseBody)
                    self.sendAndClose(raw, on: connection)
                }

            case .invalid(let reason):
                let payload = self.encodeJSON(BridgeErrorResponse(ok: false, error: reason))
                let raw = HTTPParser.serializeResponse(statusCode: 400, reason: "Bad Request", body: payload)
                self.sendAndClose(raw, on: connection)

            case .incomplete:
                if isComplete {
                    if accumulated.isEmpty {
                        self.closeConnection(connection)
                    } else {
                        let payload = self.encodeJSON(BridgeErrorResponse(ok: false, error: "Incomplete HTTP request"))
                        let raw = HTTPParser.serializeResponse(statusCode: 400, reason: "Bad Request", body: payload)
                        self.sendAndClose(raw, on: connection)
                    }
                } else {
                    self.receiveLoop(on: connection, buffer: accumulated)
                }
            }
        }
    }

    private func sendAndClose(_ data: Data, on connection: NWConnection) {
        connection.send(content: data, completion: .contentProcessed { [weak self] _ in
            self?.closeConnection(connection)
        })
    }

    private func closeConnection(_ connection: NWConnection) {
        removeConnection(connection)
        connection.stateUpdateHandler = nil
        connection.cancel()
    }

    // MARK: - Auth & Routing

    private struct PeerClassification: Sendable {
        let address: String
        let isLoopback: Bool
        let isLinkLocal: Bool

        var isTrustedLocal: Bool {
            isLoopback || isLinkLocal
        }
    }

    private static func classifyPeer(endpoint: NWEndpoint) -> PeerClassification {
        let raw: String
        switch endpoint {
        case .hostPort(let host, _):
            switch host {
            case .ipv4(let addr):
                raw = "\(addr)"
            case .ipv6(let addr):
                raw = "\(addr)"
            case .name(let name, _):
                raw = name
            @unknown default:
                raw = ""
            }
        default:
            raw = ""
        }

        var normalized = raw.lowercased()
        if let pct = normalized.firstIndex(of: "%") {
            normalized = String(normalized[..<pct])
        }
        if normalized.hasPrefix("::ffff:") {
            normalized = String(normalized.dropFirst("::ffff:".count))
        }

        let isLoopback = normalized == "127.0.0.1"
            || normalized.hasPrefix("127.")
            || normalized == "::1"
            || normalized == "localhost"
        let isLinkLocal = normalized.hasPrefix("169.254.")
            || normalized.hasPrefix("fe80:")

        return PeerClassification(address: normalized, isLoopback: isLoopback, isLinkLocal: isLinkLocal)
    }

    private func hasValidToken(in headers: [String: String]) -> Bool {
        guard let provided = headers["x-asiwin-token"] else { return false }
        return Self.constantTimeEquals(provided, sessionToken)
    }

    private static func constantTimeEquals(_ lhs: String, _ rhs: String) -> Bool {
        let a = Array(lhs.utf8)
        let b = Array(rhs.utf8)
        guard a.count == b.count else { return false }
        var diff: UInt8 = 0
        for i in 0..<a.count {
            diff |= (a[i] ^ b[i])
        }
        return diff == 0
    }

    private func route(request: ParsedHTTPRequest, peer: PeerClassification) async -> (Int, String, Data) {
        let requireTokenAlways = ProcessInfo.processInfo.environment["ASIWIN_REQUIRE_TOKEN"] == "1"
        let tokenValid = hasValidToken(in: request.headers)
        let allowControlOnLocal = !requireTokenAlways && peer.isTrustedLocal

        // 1. GET /health is always accessible (read-only non-sensitive metadata)
        if request.path == "/health" {
            guard request.method == "GET" else {
                return (405, "Method Not Allowed", encodeJSON(BridgeErrorResponse(ok: false, error: "Use GET for /health")))
            }
            let currentPort = self.boundPort ?? self.preferredPort
            let healthData: (String?, Bool, Double) = await MainActor.run {
                guard let ctrl = self.controller else { return (nil, false, 0.0) }
                return (ctrl.hardware?.modelIdentifier, ctrl.isInstalling, ctrl.overallProgress)
            }
            let response = BridgeHealthResponse(
                ok: true,
                app: "AsiWinInstaller",
                version: Self.protocolVersion,
                model: healthData.0,
                port: currentPort,
                isInstalling: healthData.1,
                overallProgress: healthData.2,
                requiresToken: !allowControlOnLocal,
                token: peer.isLoopback ? sessionToken : nil
            )
            return (200, "OK", encodeJSON(response))
        }

        // 2. Authenticate all non-health endpoints
        // Loopback (127.0.0.1/::1) and USB-C link-local (169.254.*/fe80::) are trusted in this Dev build
        // unless ASIWIN_REQUIRE_TOKEN=1 is set; external/non-link-local peers ALWAYS require X-AsiWin-Token.
        let authorized: Bool
        switch request.path {
        case "/status", "/plan", "/events":
            authorized = tokenValid || (!requireTokenAlways && peer.isTrustedLocal)
        case "/cmd":
            let usbControlOverride = ProcessInfo.processInfo.environment["ASIWIN_ALLOW_USB_CONTROL"] == "1"
            authorized = tokenValid || allowControlOnLocal || (usbControlOverride && peer.isTrustedLocal)
        default:
            return (404, "Not Found", encodeJSON(BridgeErrorResponse(ok: false, error: "Unknown endpoint: \(request.path)")))
        }

        guard authorized else {
            return (401, "Unauthorized", encodeJSON(BridgeErrorResponse(ok: false, error: "Unauthorized: valid X-AsiWin-Token header required.")))
        }

        guard let ctrl = controller else {
            return (503, "Service Unavailable", encodeJSON(BridgeErrorResponse(ok: false, error: "InstallerController is unavailable.")))
        }

        switch request.path {
        case "/status":
            guard request.method == "GET" else {
                return (405, "Method Not Allowed", encodeJSON(BridgeErrorResponse(ok: false, error: "Use GET for /status")))
            }
            let snapshot = await MainActor.run {
                BridgeStatusSnapshot(
                    hardware: ctrl.hardware,
                    availableContainers: ctrl.availableContainers,
                    selectedContainerId: ctrl.selectedContainer?.id,
                    detectedStagingPartition: ctrl.detectedStagingPartition,
                    assets: ctrl.assets,
                    discoveredImages: ctrl.discoveredImages,
                    selectedImage: ctrl.selectedImage,
                    options: ctrl.options,
                    bootProfile: ctrl.options.bootProfile,
                    winFlagsHex: ctrl.options.resolvedWinFlagsHex,
                    el2FlagsHex: ctrl.options.resolvedWinFlagsHex,
                    windowsSetupConfig: ctrl.options.windowsSetupConfig,
                    accountValidationErrors: ctrl.accountValidationErrors,
                    partitionPlan: ctrl.partitionPlan,
                    preflightChecks: ctrl.preflightChecks,
                    stageStates: ctrl.stageStates,
                    activeStage: ctrl.activeStage,
                    overallProgress: ctrl.overallProgress,
                    isScanning: ctrl.isScanning,
                    isInstalling: ctrl.isInstalling,
                    installFinished: ctrl.installFinished,
                    installSucceeded: ctrl.installSucceeded,
                    canStartInstall: ctrl.canStartInstall,
                    hasPreflightBlockers: ctrl.hasPreflightBlockers,
                    statusHeadline: ctrl.statusHeadline,
                    lastErrorMessage: ctrl.lastErrorMessage,
                    traceCount: ctrl.traceEntryCount,
                    recoveryBootCommand: ctrl.recoveryBootCommand,
                    rollbackGuidance: ctrl.rollbackGuidance
                )
            }
            return (200, "OK", encodeJSON(snapshot))

        case "/plan":
            guard request.method == "GET" else {
                return (405, "Method Not Allowed", encodeJSON(BridgeErrorResponse(ok: false, error: "Use GET for /plan")))
            }
            let planDTOs = await MainActor.run {
                ctrl.plannedCommands.map { BridgePlannedCommandDTO(from: $0) }
            }
            return (200, "OK", encodeJSON(planDTOs))

        case "/events":
            guard request.method == "GET" else {
                return (405, "Method Not Allowed", encodeJSON(BridgeErrorResponse(ok: false, error: "Use GET for /events")))
            }
            let since = max(0, Int(request.queryItems["since"] ?? "0") ?? 0)
            let allEntries = ctrl.snapshotTraceEntries()
            let total = allEntries.count
            let slice: [TraceEntry]
            if since < total {
                slice = Array(allEntries[since..<total])
            } else {
                slice = []
            }
            return (200, "OK", encodeJSON(BridgeEventsResponse(nextIndex: total, entries: slice)))

        case "/cmd":
            guard request.method == "POST" else {
                return (405, "Method Not Allowed", encodeJSON(BridgeErrorResponse(ok: false, error: "Use POST for /cmd")))
            }
            return await handleCommand(body: request.body, controller: ctrl)

        default:
            return (404, "Not Found", encodeJSON(BridgeErrorResponse(ok: false, error: "Not found")))
        }
    }

    private func handleCommand(body: Data, controller ctrl: InstallerController) async -> (Int, String, Data) {
        let cmd: BridgeCommandRequest
        do {
            cmd = try JSONDecoder().decode(BridgeCommandRequest.self, from: body)
        } catch {
            return (400, "Bad Request", encodeJSON(BridgeErrorResponse(ok: false, error: "Invalid command JSON: \(error.localizedDescription)")))
        }

        let action = cmd.action.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()

        switch action {
        case "refresh":
            await ctrl.refreshEnvironment()
            let headline = await MainActor.run { ctrl.statusHeadline }
            return (200, "OK", encodeJSON(BridgeCommandResponse(ok: true, action: action, statusHeadline: headline)))

        case "auto_partition":
            let (sizeGiB, headline) = await MainActor.run { () -> (Double, String) in
                ctrl.autoSelectOptimalPartition()
                return (ctrl.options.windowsSizeGiB, ctrl.statusHeadline)
            }
            return (200, "OK", encodeJSON(BridgeCommandResponse(
                ok: true,
                action: action,
                statusHeadline: headline,
                windowsSizeGiB: sizeGiB
            )))

        case "set_size_gib":
            guard let requested = cmd.value, requested.isFinite, requested > 0 else {
                return (400, "Bad Request", encodeJSON(BridgeCommandResponse(
                    ok: false,
                    action: action,
                    error: "Missing or invalid numeric 'value' for set_size_gib."
                )))
            }
            let finalGiB = await MainActor.run { () -> Double in
                ctrl.options.windowsSizeGiB = requested
                ctrl.recomputePlanAndPreflight()
                return ctrl.options.windowsSizeGiB
            }
            return (200, "OK", encodeJSON(BridgeCommandResponse(
                ok: true,
                action: action,
                windowsSizeGiB: finalGiB
            )))

        case "select_image":
            guard let path = cmd.path, !path.isEmpty else {
                return (400, "Bad Request", encodeJSON(BridgeCommandResponse(
                    ok: false,
                    action: action,
                    error: "Missing 'path' for select_image."
                )))
            }
            await ctrl.selectImage(url: URL(fileURLWithPath: path))
            let selectedName = await MainActor.run { ctrl.selectedImage?.fileName }
            return (200, "OK", encodeJSON(BridgeCommandResponse(
                ok: true,
                action: action,
                message: selectedName
            )))

        case "set_mode":
            guard let rawMode = cmd.mode?.trimmingCharacters(in: .whitespacesAndNewlines).uppercased(),
                  let parsedMode = ExecutionMode(rawValue: rawMode) else {
                return (400, "Bad Request", encodeJSON(BridgeCommandResponse(
                    ok: false,
                    action: action,
                    error: "Invalid 'mode'. Expected \"DRY-RUN\" or \"LIVE\"."
                )))
            }
            await MainActor.run {
                ctrl.options.mode = parsedMode
                ctrl.recomputePlanAndPreflight()
            }
            return (200, "OK", encodeJSON(BridgeCommandResponse(
                ok: true,
                action: action,
                mode: parsedMode.rawValue
            )))

        case "set_boot_profile":
            guard let rawProfile = cmd.bootProfile?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased(),
                  let parsedProfile = BootSecurityProfile(rawValue: rawProfile) else {
                return (400, "Bad Request", encodeJSON(BridgeCommandResponse(
                    ok: false,
                    action: action,
                    error: "Invalid 'bootProfile'. Expected \"gaming_wx\" or \"security_nv2\"."
                )))
            }
            let flagsHex = await MainActor.run { () -> String in
                if let whql = cmd.whqlSigned { ctrl.options.whqlSigned = whql }
                if let vault = cmd.provisionEl2Vault { ctrl.options.provisionEl2Vault = vault }
                ctrl.selectBootProfile(parsedProfile)
                return ctrl.options.resolvedWinFlagsHex
            }
            return (200, "OK", encodeJSON(BridgeCommandResponse(
                ok: true,
                action: action,
                bootProfile: parsedProfile.rawValue,
                winFlagsHex: flagsHex,
                el2FlagsHex: flagsHex
            )))

        case "set_windows_account":
            // Password is accepted strictly in-memory inside RedactedSecret and NEVER echoed or logged!
            let validationErrors: [AccountValidationError] = await MainActor.run {
                var cfg = ctrl.options.windowsSetupConfig
                if let u = cmd.username { cfg.username = u }
                if let d = cmd.displayName { cfg.displayName = d }
                if let c = cmd.computerName { cfg.computerName = c }
                if let l = cmd.locale { cfg.locale = l }
                if let tz = cmd.timezone { cfg.timezone = tz }
                if let rawBL = cmd.bitLockerPolicy,
                   let parsedBL = BitLockerPolicy(rawValue: rawBL) {
                    cfg.bitLockerPolicy = parsedBL
                }
                if let rawLayouts = cmd.keyboardLayouts, !rawLayouts.isEmpty {
                    var resolved: [WindowsKeyboardLayout] = []
                    for entry in rawLayouts {
                        let trimmed = entry.trimmingCharacters(in: .whitespacesAndNewlines)
                        if let preset = WindowsKeyboardLayout.allPresets.first(where: {
                            $0.klid.caseInsensitiveCompare(trimmed) == .orderedSame ||
                            $0.shortCode.caseInsensitiveCompare(trimmed) == .orderedSame
                        }) {
                            resolved.append(preset)
                        } else {
                            resolved.append(WindowsKeyboardLayout(klid: trimmed, displayName: trimmed, shortCode: String(trimmed.prefix(4))))
                        }
                    }
                    if !resolved.isEmpty {
                        cfg.keyboardLayouts = resolved
                    }
                }
                if let pwd = cmd.password {
                    cfg.password = RedactedSecret(pwd)
                    cfg.passwordConfirmation = RedactedSecret(cmd.passwordConfirmation ?? pwd)
                } else if let confirmPwd = cmd.passwordConfirmation {
                    cfg.passwordConfirmation = RedactedSecret(confirmPwd)
                }
                ctrl.updateWindowsSetupConfig(cfg)
                return ctrl.accountValidationErrors
            }
            let valid = validationErrors.isEmpty
            return (valid ? 200 : 400, valid ? "OK" : "Bad Request", encodeJSON(BridgeCommandResponse(
                ok: valid,
                action: action,
                message: valid ? "Windows account configuration updated." : nil,
                error: valid ? nil : validationErrors.map(\.message).joined(separator: "; "),
                accountValidationErrors: validationErrors
            )))

        case "set_flags":
            let flagsHex = await MainActor.run { () -> String in
                if let v = cmd.enableTPM2 { ctrl.options.enableTPM2 = v }
                if let v = cmd.enablePowerMMIO { ctrl.options.enablePowerMMIO = v }
                if let v = cmd.enableAudioMMIO { ctrl.options.enableAudioMMIO = v }
                if let v = cmd.enableCameraMMIO { ctrl.options.enableCameraMMIO = v }
                if let v = cmd.enableExtDPPort1 { ctrl.options.enableExtDPPort1 = v }
                if let v = cmd.enableHardwareTSO { ctrl.options.enableHardwareTSO = v }
                if let v = cmd.enableModernStandbyS0ix { ctrl.options.enableModernStandbyS0ix = v }
                if let v = cmd.whqlSigned { ctrl.options.whqlSigned = v }
                if let v = cmd.provisionEl2Vault { ctrl.options.provisionEl2Vault = v }
                ctrl.recomputePlanAndPreflight()
                return ctrl.options.resolvedWinFlagsHex
            }
            return (200, "OK", encodeJSON(BridgeCommandResponse(
                ok: true,
                action: action,
                winFlagsHex: flagsHex,
                el2FlagsHex: flagsHex
            )))

        case "start":
            let result: (Int, String, BridgeCommandResponse) = await MainActor.run {
                ctrl.recomputePlanAndPreflight()
                if ctrl.options.mode == .live && cmd.confirm != "INSTALL WIN11" {
                    return (
                        400,
                        "Bad Request",
                        BridgeCommandResponse(
                            ok: false,
                            action: action,
                            error: "LIVE installation refused: payload must include confirm == \"INSTALL WIN11\".",
                            mode: ctrl.options.mode.rawValue,
                            started: false,
                            isInstalling: ctrl.isInstalling
                        )
                    )
                }
                if ctrl.isInstalling {
                    return (
                        409,
                        "Conflict",
                        BridgeCommandResponse(
                            ok: false,
                            action: action,
                            error: "Installation is already running.",
                            mode: ctrl.options.mode.rawValue,
                            started: false,
                            isInstalling: true
                        )
                    )
                }
                if !ctrl.canStartInstall {
                    let blockers = ctrl.preflightChecks
                        .filter { $0.severity == .blocker }
                        .map { "\($0.title): \($0.detail)" }
                        .joined(separator: "; ")
                    return (
                        400,
                        "Bad Request",
                        BridgeCommandResponse(
                            ok: false,
                            action: action,
                            error: blockers.isEmpty ? "Cannot start installation in current state." : "Preflight blockers: \(blockers)",
                            mode: ctrl.options.mode.rawValue,
                            started: false,
                            isInstalling: false
                        )
                    )
                }

                let modeStr = ctrl.options.mode.rawValue
                Task { @MainActor in
                    await ctrl.startInstallation()
                }
                return (
                    200,
                    "OK",
                    BridgeCommandResponse(
                        ok: true,
                        action: action,
                        message: "Installation started (\(modeStr)).",
                        mode: modeStr,
                        started: true,
                        isInstalling: true
                    )
                )
            }
            return (result.0, result.1, encodeJSON(result.2))

        case "cancel":
            let installing = await MainActor.run { () -> Bool in
                ctrl.cancelInstallation()
                return ctrl.isInstalling
            }
            return (200, "OK", encodeJSON(BridgeCommandResponse(
                ok: true,
                action: action,
                isInstalling: installing
            )))

        case "reset":
            let headline = await MainActor.run { () -> String in
                ctrl.resetToSetup()
                return ctrl.statusHeadline
            }
            return (200, "OK", encodeJSON(BridgeCommandResponse(
                ok: true,
                action: action,
                statusHeadline: headline
            )))

        case "export_trace":
            let exportResult: (URL?, String?) = await MainActor.run {
                let url: URL?
                if let customDir = cmd.directory, !customDir.isEmpty {
                    url = ctrl.exportTraceBundle(to: URL(fileURLWithPath: customDir, isDirectory: true))
                } else {
                    url = ctrl.exportTraceBundle()
                }
                return (url, ctrl.lastErrorMessage)
            }
            guard let jsonURL = exportResult.0 else {
                return (500, "Internal Server Error", encodeJSON(BridgeCommandResponse(
                    ok: false,
                    action: action,
                    error: exportResult.1 ?? "Failed to export trace bundle."
                )))
            }
            let logURL = jsonURL.deletingPathExtension().appendingPathExtension("log")
            return (200, "OK", encodeJSON(BridgeCommandResponse(
                ok: true,
                action: action,
                exportedPath: jsonURL.path,
                logPath: logURL.path
            )))

        default:
            return (400, "Bad Request", encodeJSON(BridgeCommandResponse(
                ok: false,
                action: action,
                error: "Unsupported command action: \(action)"
            )))
        }
    }

    // MARK: - Persistence & Helpers

    private func encodeJSON<T: Encodable>(_ value: T) -> Data {
        let encoder = JSONEncoder()
        encoder.dateEncodingStrategy = .iso8601
        encoder.outputFormatting = [.sortedKeys]
        return (try? encoder.encode(value)) ?? Data("{\"ok\":false,\"error\":\"JSON encoding failed\"}".utf8)
    }

    private func ensureLogsDirectoryExists() {
        let dir = logsDirectory
        ioQueue.async {
            try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        }
    }

    private func writeEndpointMetadata(port: UInt16, startedAt: Date) {
        let metadata = BridgeEndpointMetadata(
            port: port,
            token: sessionToken,
            pid: getpid(),
            startedAt: startedAt,
            bonjourType: Self.bonjourServiceType,
            bonjourName: bonjourName,
            hostName: hostName,
            ndjsonPath: ndjsonFileURL.path
        )
        let dir = logsDirectory
        let finalURL = endpointMetadataURL
        ioQueue.async {
            do {
                try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
                let encoder = JSONEncoder()
                encoder.dateEncodingStrategy = .iso8601
                encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
                let data = try encoder.encode(metadata)
                Self.atomicWriteFile(data, to: finalURL, mode: 0o600)
            } catch {
                // Best effort metadata write.
            }
        }
    }

    private func cleanupEndpointMetadataIfOwned(port: UInt16) {
        let finalURL = endpointMetadataURL
        let currentPid = getpid()
        ioQueue.async {
            guard let data = try? Data(contentsOf: finalURL) else { return }
            let decoder = JSONDecoder()
            decoder.dateDecodingStrategy = .iso8601
            guard let meta = try? decoder.decode(BridgeEndpointMetadata.self, from: data) else { return }
            if meta.pid == currentPid && meta.port == port {
                try? FileManager.default.removeItem(at: finalURL)
            }
        }
    }

    private static func atomicWriteFile(_ data: Data, to url: URL, mode: mode_t) {
        let tmpURL = url.deletingLastPathComponent()
            .appendingPathComponent(".\(url.lastPathComponent).tmp.\(UUID().uuidString)")
        let fd = open(tmpURL.path, O_WRONLY | O_CREAT | O_TRUNC, mode)
        guard fd >= 0 else { return }
        _ = fchmod(fd, mode)
        let written = writeAll(data, to: fd)
        close(fd)
        if written {
            if rename(tmpURL.path, url.path) != 0 {
                try? FileManager.default.removeItem(at: tmpURL)
            }
        } else {
            try? FileManager.default.removeItem(at: tmpURL)
        }
    }

    private static func appendBytes(_ data: Data, to url: URL) {
        let fd = open(url.path, O_WRONLY | O_CREAT | O_APPEND, 0o644)
        guard fd >= 0 else { return }
        _ = writeAll(data, to: fd)
        close(fd)
    }

    private static func writeAll(_ data: Data, to fd: Int32) -> Bool {
        data.withUnsafeBytes { rawBuffer -> Bool in
            guard let base = rawBuffer.baseAddress else { return true }
            var remaining = rawBuffer.count
            var offset = 0
            while remaining > 0 {
                let n = Darwin.write(fd, base.advanced(by: offset), remaining)
                if n < 0 {
                    if errno == EINTR { continue }
                    return false
                }
                if n == 0 { return false }
                offset += n
                remaining -= n
            }
            return true
        }
    }

    private static func generateSessionToken() -> String {
        var rng = SystemRandomNumberGenerator()
        var hex = ""
        hex.reserveCapacity(32)
        for _ in 0..<16 {
            let byte = UInt8.random(in: 0...255, using: &rng)
            hex += String(format: "%02x", byte)
        }
        return hex
    }
}
