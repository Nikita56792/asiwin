import Combine
import Foundation

private final class TraceSinkHub: @unchecked Sendable {
    private let lock = NSLock()
    private var sinks: [UUID: @Sendable (TraceEntry) -> Void] = [:]

    func add(_ sink: @escaping @Sendable (TraceEntry) -> Void) -> UUID {
        let id = UUID()
        lock.lock()
        sinks[id] = sink
        lock.unlock()
        return id
    }

    func remove(_ id: UUID) {
        lock.lock()
        sinks.removeValue(forKey: id)
        lock.unlock()
    }

    func emit(_ entry: TraceEntry) {
        lock.lock()
        let snapshot = Array(sinks.values)
        lock.unlock()
        for sink in snapshot {
            sink(entry)
        }
    }
}

private final class TelemetryBridgeBox: @unchecked Sendable {
    private let lock = NSLock()
    private var _bridge: DevTelemetryBridge?

    var bridge: DevTelemetryBridge? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _bridge
        }
        set {
            lock.lock()
            let previous = _bridge
            _bridge = newValue
            lock.unlock()
            if let previous, previous !== newValue {
                previous.stop()
            }
        }
    }

    func stopCurrent() {
        lock.lock()
        let current = _bridge
        _bridge = nil
        lock.unlock()
        current?.stop()
    }
}

private enum PipelineProgressEvent: Sendable {
    case stage(PipelineStage, StageStatus, Double, String, Int64?)
    case overall(Double, String)
}

@MainActor
public final class InstallerController: ObservableObject {
    @Published public var hardware: HardwareSnapshot?
    @Published public var selectedContainerId: String? = nil
    @Published public var detectedStagingPartition: StagingPartitionInfo? = nil
    @Published public var reclaimPlannedCommands: [PlannedCommand] = []
    @Published public var isReclaimingStaging: Bool = false
    @Published public var reclaimStatusMessage: String? = nil
    @Published public var isCleaningResidue: Bool = false
    @Published public var residueStatusMessage: String? = nil
    @Published public var assets: AssetInventory?
    @Published public var discoveredImages: [WindowsImageInfo] = []
    @Published public var selectedImage: WindowsImageInfo?
    @Published public var options: InstallOptions = InstallOptions()
    @Published public var accountValidationErrors: [AccountValidationError] = []
    @Published public var partitionPlan: PartitionPlan?
    @Published public var preflightChecks: [PreflightCheckResult] = []
    @Published public var plannedCommands: [PlannedCommand] = []
    @Published public var stageStates: [StageProgressState] = PipelineStage.allCases.map { StageProgressState(stage: $0) }
    @Published public var activeStage: PipelineStage? = nil
    @Published public var overallProgress: Double = 0.0
    @Published public var isScanning: Bool = false
    @Published public var isInstalling: Bool = false
    @Published public var installFinished: Bool = false
    @Published public var installSucceeded: Bool = false
    @Published public var statusHeadline: String = "Готов к проверке и установке"
    @Published public var lastErrorMessage: String? = nil
    @Published public var traceEntries: [TraceEntry] = []
    @Published public var lastExportedTraceURL: URL? = nil
    @Published public var rollbackGuidance: [String] = []
    @Published public var recoveryBootCommand: String = ""
    @Published public var remoteBridgeConnected: Bool = false
    @Published public var remoteBridgePort: UInt16? = nil

    public var telemetryBridge: DevTelemetryBridge? {
        bridgeBox.bridge
    }

    private let traceLogger: TraceLogger
    private let traceSinkHub = TraceSinkHub()
    private let bridgeBox = TelemetryBridgeBox()
    private var installTask: Task<Void, Never>? = nil
    private var isPartitionAutoSelected: Bool = true
    private var hasUserEditedComputerName: Bool = false
    internal var dryRunStepDelayMs: UInt64 = 180

    public init(
        autoStartTelemetryBridge: Bool = true,
        bridgePort: UInt16 = DevTelemetryBridge.defaultPort,
        bridgeLogsDirectory: URL? = nil
    ) {
        let logger = TraceLogger(maxEntries: 5_000)
        self.traceLogger = logger
        let sinkHub = self.traceSinkHub
        logger.setOnEntry { [weak self] entry in
            sinkHub.emit(entry)
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.traceEntries.append(entry)
                if self.traceEntries.count > 5_000 {
                    self.traceEntries.removeFirst(self.traceEntries.count - 5_000)
                }
            }
        }

        self.accountValidationErrors = WindowsAccountValidator.validate(self.options.windowsSetupConfig)

        if autoStartTelemetryBridge && ProcessInfo.processInfo.environment["ASIWIN_DISABLE_BRIDGE"] != "1" {
            let underTests = Self.isRunningUnderTests
            let effectivePort: UInt16 = (underTests && bridgeLogsDirectory == nil && bridgePort == DevTelemetryBridge.defaultPort) ? 0 : bridgePort
            let effectiveLogsDir: URL? = bridgeLogsDirectory ?? (
                underTests
                    ? FileManager.default.temporaryDirectory
                        .appendingPathComponent("asiwin-test-bridge-\(UUID().uuidString)", isDirectory: true)
                    : nil
            )
            let bridge = DevTelemetryBridge(
                controller: self,
                preferredPort: effectivePort,
                enableBonjour: !underTests,
                logsDirectory: effectiveLogsDir
            )
            attachTelemetryBridge(bridge)
            bridge.start()
        }
    }

    deinit {
        bridgeBox.stopCurrent()
    }

    private static var isRunningUnderTests: Bool {
        let env = ProcessInfo.processInfo.environment
        if env["XCTestConfigurationFilePath"] != nil || env["SWIFT_TESTING_ENABLED"] != nil {
            return true
        }
        let procName = ProcessInfo.processInfo.processName.lowercased()
        return procName.contains("xctest") || procName.contains("swiftpm-testing-helper")
    }

    public func attachTelemetryBridge(_ bridge: DevTelemetryBridge) {
        bridge.onStateChange = { [weak self] connected, port in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.remoteBridgeConnected = connected
                self.remoteBridgePort = port
            }
        }
        bridgeBox.bridge = bridge
        remoteBridgeConnected = bridge.isRunning
        remoteBridgePort = bridge.boundPort
    }

    public func stopTelemetryBridge() {
        bridgeBox.stopCurrent()
        remoteBridgeConnected = false
        remoteBridgePort = nil
    }

    nonisolated internal func addTraceSink(_ sink: @escaping @Sendable (TraceEntry) -> Void) -> UUID {
        traceSinkHub.add(sink)
    }

    nonisolated internal func removeTraceSink(_ id: UUID) {
        traceSinkHub.remove(id)
    }

    nonisolated internal func snapshotTraceEntries() -> [TraceEntry] {
        traceLogger.snapshotEntries()
    }

    nonisolated internal var traceEntryCount: Int {
        traceLogger.count
    }

    // MARK: - Upfront Boot Profile & Windows Account API (for 6-Step SwiftUI Wizard & DevTelemetryBridge)

    public var bootProfile: BootSecurityProfile {
        get { options.bootProfile }
        set { selectBootProfile(newValue) }
    }

    public var windowsSetupConfig: WindowsSetupConfig {
        get { options.windowsSetupConfig }
        set { updateWindowsSetupConfig(newValue) }
    }

    public var hasAccountValidationErrors: Bool {
        !accountValidationErrors.isEmpty
    }

    public func selectBootProfile(_ profile: BootSecurityProfile) {
        options.bootProfile = profile
        traceLogger.info(
            .preflight,
            "Выбран профиль загрузки: \(profile.rawValue) (\(profile.shortTitle)), WIN_FLAGS=\(options.resolvedWinFlagsHex)"
        )
        recomputePlanAndPreflight()
    }

    public func updateWindowsSetupConfig(_ config: WindowsSetupConfig) {
        if config.computerName != options.windowsSetupConfig.computerName {
            hasUserEditedComputerName = true
        }
        var updated = config
        if updated.detectedWimUILanguage == nil {
            updated.detectedWimUILanguage = selectedImage?.detectedUILanguage
        }
        options.windowsSetupConfig = updated
        // NEVER log raw password or passwordConfirmation!
        traceLogger.info(
            .preflight,
            "Обновлена конфигурация учётной записи Windows: user=\(updated.username), host=\(updated.computerName), locale=\(updated.locale), bitLocker=\(updated.bitLockerPolicy.rawValue), passwordSet=\(updated.hasPasswordConfigured)"
        )
        recomputePlanAndPreflight()
    }

    public func setWindowsPassword(_ password: String, confirmation: String) {
        options.windowsSetupConfig.password = RedactedSecret(password)
        options.windowsSetupConfig.passwordConfirmation = RedactedSecret(confirmation)
        // NEVER log password contents!
        traceLogger.info(
            .preflight,
            "Обновлён пароль учётной записи Windows (set=\(!password.isEmpty), redacted)."
        )
        recomputePlanAndPreflight()
    }

    public var canStartInstall: Bool {
        !isScanning && !isInstalling && !hasPreflightBlockers && !hasAccountValidationErrors && selectedImage != nil && partitionPlan != nil
    }

    public var hasPreflightBlockers: Bool {
        preflightChecks.contains { $0.severity == .blocker }
    }

    public var availableContainers: [DiskContainerInfo] {
        guard let hw = hardware else { return [] }
        if !hw.eligibleContainers.isEmpty {
            return hw.eligibleContainers
        }
        if let primary = hw.primaryContainer {
            return [primary]
        }
        return []
    }

    public var selectedContainer: DiskContainerInfo? {
        if let selectedId = selectedContainerId,
           let matched = availableContainers.first(where: { $0.id == selectedId }) {
            return matched
        }
        return availableContainers.first ?? hardware?.primaryContainer
    }

    public var detectedLeftoverResidue: PreviousInstallResidue? {
        guard let res = selectedContainer?.residue, res.hasResidue else { return nil }
        return res
    }

    public var currentStagingBytes: UInt64 {
        SafetyPolicy.computeStagingPartitionBytes(for: selectedImage, assets: assets)
    }

    public var maxSafeWindowsGiB: Double {
        SafetyPolicy.maxSafeWindowsGiB(
            for: selectedContainer,
            stagingBytes: currentStagingBytes,
            macOSVersion: hardware?.macOSVersion,
            includeEl2Vault: options.provisionEl2Vault
        )
    }

    public var minSafeWindowsGiB: Double {
        Double(PartitionPlan.minWindowsSizeBytes) / Double(SafetyPolicy.gibBytes)
    }

    public var oneCommand1TRInstruction: String {
        StubOSManager.oneCommand1TRInstruction()
    }

    public var boardProfile: MacBoardProfile? {
        hardware?.boardProfile
    }

    public var guestRAMBudget: GuestRAMBudget? {
        hardware?.guestRAMBudget
    }

    public func selectTargetContainer(_ container: DiskContainerInfo) {
        selectedContainerId = container.id
        traceLogger.info(
            .partition,
            "Выбран целевой том APFS: \(container.volumeName) (\(container.containerDisk) / \(container.apfsPhysicalStore), свободно \(ByteFormat.gib(container.freeBytes)))"
        )
        autoSelectOptimalPartition()
    }

    public func refreshEnvironment() async {
        guard !isScanning else { return }
        isScanning = true
        statusHeadline = "Сканирование Mac, APFS и образов Windows 11…"
        traceLogger.info(.preflight, "Начато read-only сканирование системы и ассетов.")

        let customRoot = options.customRepoRoot
        let scanResult = await Task.detached(priority: .userInitiated) {
            let hw = HardwareInspector.captureSnapshot()
            let inv = ImageInspector.discoverAssets(hardware: hw, customRepoRoot: customRoot)
            let imgs = ImageInspector.discoverImages(repoRoot: inv.repoRoot, wimlibPath: hw.wimlibPath)
            return (hw, inv, imgs)
        }.value

        self.hardware = scanResult.0
        self.assets = scanResult.1
        self.discoveredImages = scanResult.2
        self.detectedStagingPartition = scanResult.0.detectedStagingPartition

        // Default NetBIOS computer name to ASIWIN-<BOARD> if user hasn't customized it
        if !hasUserEditedComputerName && options.windowsSetupConfig.computerName == "ASIWIN-MAC",
           let boardId = scanResult.0.boardProfile?.boardId {
            let candidate = String("ASIWIN-\(boardId.uppercased())".prefix(15))
            if WindowsAccountValidator.validateComputerName(candidate).isEmpty {
                options.windowsSetupConfig.computerName = candidate
            }
        }

        let containers = availableContainers
        if let currentId = selectedContainerId, containers.contains(where: { $0.id == currentId }) {
            // keep current selection
        } else {
            self.selectedContainerId = containers.first?.id
        }

        if let staging = detectedStagingPartition {
            reclaimPlannedCommands = SafetyPolicy.buildReclaimPlan(staging: staging)
            traceLogger.info(
                .preflight,
                "Обнаружен временный раздел \(staging.volumeName) (\(staging.deviceIdentifier), \(ByteFormat.gib(staging.sizeBytes))), маркер завершения=\(staging.completionMarkerPresent)"
            )
        } else {
            reclaimPlannedCommands = []
        }

        traceLogger.info(
            .preflight,
            "Обнаружен Mac: \(scanResult.0.modelIdentifier) (\(scanResult.0.socProfile.marketingName), \(scanResult.0.socProfile.socId)), Serial=\(scanResult.0.serialNumber)"
        )
        if let container = selectedContainer {
            traceLogger.info(
                .preflight,
                "APFS контейнер: \(container.volumeName) / \(container.containerDisk) (\(container.apfsPhysicalStore)), всего \(ByteFormat.gib(container.totalBytes)), свободно \(ByteFormat.gib(container.freeBytes)), доступно контейнеров: \(containers.count)"
            )
        } else {
            traceLogger.warn(.preflight, "Основной внутренний APFS контейнер не обнаружен.")
        }
        let bundleNote = scanResult.1.standaloneBundleRoot.map { ", bundle=\($0)" } ?? ""
        let fwNote = scanResult.1.firmwarePackValid ? ", \(scanResult.1.firmwarePackSummary)" : ""
        let btNote = scanResult.1.appleBtBundlePresent ? " (вкл. AppleBt)" : ""
        traceLogger.info(
            .preflight,
            "Ассеты: \(scanResult.1.bootBinSummary), драйверов: \(scanResult.1.signedDriverCount)/\(AssetInventory.expectedSignedDriverCount)\(btNote)\(fwNote), образов: \(scanResult.2.count)\(bundleNote)"
        )

        if let current = selectedImage {
            if let updated = discoveredImages.first(where: { $0.path == current.path }) {
                selectedImage = updated
            }
        } else if let best = discoveredImages.first(where: { $0.isRecommended }) ?? discoveredImages.first(where: { $0.isARM64Verified }) ?? discoveredImages.first {
            selectedImage = best
            if let firstEdition = best.editions.first {
                options.selectedWimIndex = firstEdition.index
            }
            traceLogger.info(.preflight, "Автовыбран образ Windows 11: \(best.fileName) [\(best.kind.rawValue)]")
        }

        options.windowsSetupConfig.detectedWimUILanguage = selectedImage?.detectedUILanguage

        autoSelectOptimalPartition()
        isScanning = false
        statusHeadline = hasPreflightBlockers
            ? "Требуется устранить блокирующие замечания перед запуском"
            : "Система проверена и готова к запуску (\(options.mode.displayTitle))"
    }

    public func selectImage(url: URL) async {
        let wimlib = hardware?.wimlibPath
        traceLogger.info(.preflight, "Инспекция выбранного образа: \(url.path)")

        let inspected = await Task.detached(priority: .userInitiated) {
            ImageInspector.inspectImage(at: url, wimlibPath: wimlib)
        }.value

        if !discoveredImages.contains(where: { $0.path == inspected.path }) {
            discoveredImages.insert(inspected, at: 0)
        }
        selectDiscoveredImage(inspected)
    }

    public func selectDiscoveredImage(_ image: WindowsImageInfo) {
        selectedImage = image
        if let firstEdition = image.editions.first {
            options.selectedWimIndex = firstEdition.index
        } else {
            options.selectedWimIndex = 1
        }
        options.windowsSetupConfig.detectedWimUILanguage = image.detectedUILanguage
        traceLogger.info(
            .preflight,
            "Выбран образ: \(image.fileName) [\(image.kind.rawValue)], ARM64=\(image.isARM64Verified), UILang=\(image.detectedUILanguage ?? "unknown"), \(image.magicSummary)"
        )
        recomputePlanAndPreflight()
    }

    public func autoSelectOptimalPartition() {
        isPartitionAutoSelected = true
        let stagingBytes = currentStagingBytes
        if let container = selectedContainer,
           let optimal = SafetyPolicy.computeAutoPartitionPlan(
               container: container,
               requestedWinGiB: nil,
               autoSelect: true,
               stagingBytes: stagingBytes,
               macOSVersion: hardware?.macOSVersion,
               includeEl2Vault: options.provisionEl2Vault
           ) {
            partitionPlan = optimal
            options.windowsSizeGiB = Double(optimal.win11Bytes) / Double(SafetyPolicy.gibBytes)
            traceLogger.info(
                .partition,
                "Авто-подбор раздела WIN11 на «\(container.volumeName)»: \(ByteFormat.gib(optimal.win11Bytes)) + \(optimal.stagingVolumeName) \(ByteFormat.gib(optimal.stagingBytes)) + WINESP \(optimal.winEspBytes / SafetyPolicy.mibBytes) МБ + VAULT \(optimal.el2VaultBytes / SafetyPolicy.mibBytes) МБ, остаток macOS: \(ByteFormat.gib(optimal.macOSRemainingFreeBytes))"
            )
        } else {
            partitionPlan = nil
        }
        recomputePlanAndPreflight()
    }

    public func recomputePlanAndPreflight() {
        let activeContainer = selectedContainer
        let stagingBytes = currentStagingBytes

        accountValidationErrors = WindowsAccountValidator.validate(options.windowsSetupConfig)

        if let container = activeContainer {
            let currentAuto = isPartitionAutoSelected && partitionPlan != nil &&
                partitionPlan?.apfsPhysicalStore == container.apfsPhysicalStore &&
                abs((Double(partitionPlan?.win11Bytes ?? 0) / Double(SafetyPolicy.gibBytes)) - options.windowsSizeGiB) < 0.5
            isPartitionAutoSelected = currentAuto
            partitionPlan = SafetyPolicy.computeAutoPartitionPlan(
                container: container,
                requestedWinGiB: options.windowsSizeGiB,
                autoSelect: currentAuto,
                stagingBytes: stagingBytes,
                macOSVersion: hardware?.macOSVersion,
                includeEl2Vault: options.provisionEl2Vault
            )
            if let plan = partitionPlan {
                let clampedGiB = Double(plan.win11Bytes) / Double(SafetyPolicy.gibBytes)
                if abs(options.windowsSizeGiB - clampedGiB) >= 0.5 {
                    options.windowsSizeGiB = clampedGiB
                }
            }
        } else {
            partitionPlan = nil
        }

        if let staging = detectedStagingPartition ?? hardware?.detectedStagingPartition {
            detectedStagingPartition = staging
            reclaimPlannedCommands = SafetyPolicy.buildReclaimPlan(staging: staging)
        } else {
            reclaimPlannedCommands = []
        }

        preflightChecks = SafetyPolicy.evaluatePreflight(
            hardware: hardware,
            image: selectedImage,
            plan: partitionPlan,
            assets: assets,
            options: options,
            targetContainer: activeContainer
        )

        plannedCommands = SafetyPolicy.buildExecutionPlan(
            hardware: hardware,
            image: selectedImage,
            plan: partitionPlan,
            assets: assets,
            options: options,
            targetContainer: activeContainer
        )

        recoveryBootCommand = SafetyPolicy.buildRecoveryBootCommand(
            hardware: hardware,
            assets: assets,
            options: options
        )

        rollbackGuidance = SafetyPolicy.buildRollbackGuidance(
            hardware: hardware,
            plan: partitionPlan
        )
    }

    public func previewReclaimStaging() {
        guard let staging = detectedStagingPartition else {
            reclaimStatusMessage = "Временный раздел ASIWIN_TMP не обнаружен."
            return
        }
        let cmds = SafetyPolicy.buildReclaimPlan(staging: staging)
        reclaimPlannedCommands = cmds
        let allSafe = cmds.allSatisfy { SafetyPolicy.validateReclaimCommandSafety($0, staging: staging) }
        if allSafe {
            let preview = cmds.map(\.renderedCommandLine).joined(separator: "\n")
            reclaimStatusMessage = "Dry-Run предпросмотр (\(cmds.count) команд, 0 изменений диска):\n\(preview)"
            traceLogger.info(.partition, "[DRY-RUN] Предпросмотр очистки \(staging.volumeName) (\(staging.deviceIdentifier)) -> \(staging.apfsPhysicalStore): \(cmds.count) команд прошли SafetyPolicy.")
        } else {
            reclaimStatusMessage = "SafetyPolicy отклонила план очистки временного раздела."
            traceLogger.error(.partition, "SafetyPolicy отклонила план очистки \(staging.volumeName).")
        }
    }

    public func reclaimStagingPartition(dryRun: Bool) async {
        guard !isReclaimingStaging else { return }
        guard let staging = detectedStagingPartition else {
            reclaimStatusMessage = "Временный раздел ASIWIN_TMP не обнаружен."
            return
        }

        isReclaimingStaging = true
        reclaimStatusMessage = dryRun
            ? "Проверка (Dry-Run) возврата места \(staging.volumeName)…"
            : "Удаление \(staging.volumeName) и возврат места в macOS…"

        let cmds = SafetyPolicy.buildReclaimPlan(staging: staging)
        reclaimPlannedCommands = cmds

        let pipeline = InstallPipeline(logger: traceLogger, dryRunStepDelayMs: dryRunStepDelayMs)
        let result = await pipeline.executeReclaim(staging: staging, plannedCommands: cmds, dryRun: dryRun)

        isReclaimingStaging = false
        if result.succeeded {
            if dryRun {
                reclaimStatusMessage = "Dry-Run успешен: \(cmds.count) команд проверены SafetyPolicy (0 изменений диска)."
            } else {
                reclaimStatusMessage = "Готово! Раздел \(staging.volumeName) удалён, место возвращено в macOS."
                await refreshEnvironment()
            }
        } else {
            reclaimStatusMessage = result.errorMessage ?? "Не удалось очистить временный раздел."
        }
    }

    public func cleanupPreviousInstallResidue(dryRun: Bool = false) async {
        guard !isCleaningResidue, !isInstalling else { return }
        guard let residue = detectedLeftoverResidue else {
            residueStatusMessage = "Остаточные разделы прошлой установки не обнаружены."
            return
        }

        isCleaningResidue = true
        residueStatusMessage = dryRun
            ? "Проверка (Dry-Run) очистки остатков прошлой установки…"
            : "Удаление остаточных разделов (\(residue.summaryDescription)) и возврат места в macOS…"

        let cmds = SafetyPolicy.buildLeftoverCleanupPlan(residue: residue)
        let pipeline = InstallPipeline(logger: traceLogger, dryRunStepDelayMs: dryRunStepDelayMs)
        let result = await pipeline.executeLeftoverCleanup(residue: residue, plannedCommands: cmds, dryRun: dryRun)

        isCleaningResidue = false
        if result.succeeded {
            if dryRun {
                residueStatusMessage = "Dry-Run успешен: \(cmds.count) команд прошли проверку SafetyPolicy (0 изменений диска)."
            } else {
                residueStatusMessage = "Готово! Остатки прошлой установки удалены, место возвращено в macOS."
                await refreshEnvironment()
                autoSelectOptimalPartition()
            }
        } else {
            residueStatusMessage = result.errorMessage ?? "Не удалось очистить остатки прошлой установки."
        }
    }

    public func startInstallation() async {
        recomputePlanAndPreflight()
        guard canStartInstall else {
            let reason = hasAccountValidationErrors
                ? "Запуск невозможен: исправьте ошибки в параметрах учётной записи Windows (\(accountValidationErrors.map(\.message).joined(separator: "; ")))."
                : "Запуск невозможен: устраните блокирующие пункты Preflight."
            lastErrorMessage = reason
            traceLogger.error(.preflight, reason)
            return
        }

        isInstalling = true
        installFinished = false
        installSucceeded = false
        lastErrorMessage = nil
        overallProgress = 0.0
        activeStage = .preflight
        stageStates = PipelineStage.allCases.map { StageProgressState(stage: $0) }
        statusHeadline = options.mode == .dryRun
            ? "Выполняется симуляция (Dry-Run)…"
            : "Выполняется установка Windows 11 ARM64…"

        let hwSnapshot = hardware
        let imgSnapshot = selectedImage
        let planSnapshot = partitionPlan
        let assetsSnapshot = assets
        let optsSnapshot = options
        let cmdsSnapshot = plannedCommands
        let pipeline = InstallPipeline(logger: traceLogger, dryRunStepDelayMs: dryRunStepDelayMs)

        // Strictly serialize all stage/progress updates on MainActor via a FIFO AsyncStream
        // and drain it completely BEFORE applying final completion state (zero race conditions!).
        let (progressStream, progressContinuation) = AsyncStream<PipelineProgressEvent>.makeStream()
        let consumerTask = Task { @MainActor [weak self] in
            for await event in progressStream {
                guard let self else { continue }
                switch event {
                case .stage(let stage, let status, let progress, let detail, let durationMs):
                    if status == .running {
                        self.activeStage = stage
                    }
                    if let idx = self.stageStates.firstIndex(where: { $0.stage == stage }) {
                        self.stageStates[idx].status = status
                        self.stageStates[idx].progress = progress
                        self.stageStates[idx].detail = detail
                        if let durationMs {
                            self.stageStates[idx].durationMs = durationMs
                        }
                    }
                case .overall(let progress, let headline):
                    self.overallProgress = progress
                    self.statusHeadline = headline
                }
            }
        }

        let callbacks = PipelineCallbacks(
            onStageUpdate: { stage, status, progress, detail, durationMs in
                progressContinuation.yield(.stage(stage, status, progress, detail, durationMs))
            },
            onOverallProgress: { progress, headline in
                progressContinuation.yield(.overall(progress, headline))
            }
        )

        let task = Task<Void, Never> {
            let result = await pipeline.execute(
                hardware: hwSnapshot,
                image: imgSnapshot,
                plan: planSnapshot,
                assets: assetsSnapshot,
                options: optsSnapshot,
                plannedCommands: cmdsSnapshot,
                callbacks: callbacks
            )

            progressContinuation.finish()
            await consumerTask.value

            await MainActor.run {
                self.isInstalling = false
                self.activeStage = nil
                self.installFinished = true
                self.installSucceeded = result.succeeded
                self.lastErrorMessage = result.errorMessage
                if result.succeeded {
                    self.overallProgress = 1.0
                    self.statusHeadline = optsSnapshot.mode == .dryRun
                        ? "Симуляция (Dry-Run) успешно завершена"
                        : "Установка Windows 11 ARM64 успешно завершена"
                } else if result.cancelled {
                    self.statusHeadline = "Установка отменена"
                } else {
                    self.statusHeadline = "Установка остановлена из-за ошибки"
                }
            }

            if optsSnapshot.mode == .live {
                await self.refreshEnvironment()
            }
        }

        installTask = task
        await task.value
        installTask = nil
    }

    public func cancelInstallation() {
        guard isInstalling else { return }
        installTask?.cancel()
        traceLogger.warn(activeStage ?? .preflight, "Запрошена отмена установки пользователем.")
        statusHeadline = options.mode == .live
            ? "Отмена: автоматический откат разделов и возврат места в macOS…"
            : "Отмена операции…"
    }

    public func resetToSetup() {
        installTask?.cancel()
        installTask = nil
        isInstalling = false
        installFinished = false
        installSucceeded = false
        activeStage = nil
        overallProgress = 0.0
        lastErrorMessage = nil
        stageStates = PipelineStage.allCases.map { StageProgressState(stage: $0) }
        statusHeadline = "Готов к проверке и установке"
        recomputePlanAndPreflight()
    }

    public func clearTrace() {
        traceLogger.clear()
        traceEntries.removeAll()
    }

    public func exportTraceBundle() -> URL? {
        let desktop = FileManager.default.urls(for: .desktopDirectory, in: .userDomainMask).first
            ?? FileManager.default.temporaryDirectory
        return exportTraceBundle(to: desktop)
    }

    public func exportTraceBundle(to directory: URL) -> URL? {
        let snapshot = TraceBundleSnapshot(
            exportedAt: Date(),
            hardware: hardware,
            assets: assets,
            selectedImage: selectedImage,
            options: options,
            partitionPlan: partitionPlan,
            preflightChecks: preflightChecks,
            plannedCommands: plannedCommands,
            stageStates: stageStates,
            recoveryBootCommand: recoveryBootCommand,
            rollbackGuidance: rollbackGuidance,
            entries: traceLogger.snapshotEntries()
        )

        do {
            let exported = try traceLogger.exportBundle(to: directory, snapshot: snapshot)
            lastExportedTraceURL = exported.jsonURL
            traceLogger.info(.verify, "Экспортирован отчёт трассировки: \(exported.jsonURL.path) и \(exported.logURL.path)")
            return exported.jsonURL
        } catch {
            lastErrorMessage = "Ошибка экспорта трассировки: \(error.localizedDescription)"
            traceLogger.error(.verify, lastErrorMessage ?? "Trace export error")
            return nil
        }
    }
}
