import Foundation

public struct PipelineCallbacks: Sendable {
    public let onStageUpdate: @Sendable (PipelineStage, StageStatus, Double, String, Int64?) -> Void
    public let onOverallProgress: @Sendable (Double, String) -> Void

    public init(
        onStageUpdate: @escaping @Sendable (PipelineStage, StageStatus, Double, String, Int64?) -> Void,
        onOverallProgress: @escaping @Sendable (Double, String) -> Void
    ) {
        self.onStageUpdate = onStageUpdate
        self.onOverallProgress = onOverallProgress
    }
}

public struct PipelineResult: Sendable {
    public let succeeded: Bool
    public let cancelled: Bool
    public let errorMessage: String?

    public init(succeeded: Bool, cancelled: Bool, errorMessage: String? = nil) {
        self.succeeded = succeeded
        self.cancelled = cancelled
        self.errorMessage = errorMessage
    }
}

public final class InstallPipeline: @unchecked Sendable {
    private let logger: TraceLogger
    public let dryRunStepDelayMs: UInt64

    public init(logger: TraceLogger, dryRunStepDelayMs: UInt64 = 180) {
        self.logger = logger
        self.dryRunStepDelayMs = dryRunStepDelayMs
    }

    public func execute(
        hardware: HardwareSnapshot?,
        image: WindowsImageInfo?,
        plan: PartitionPlan?,
        assets: AssetInventory?,
        options: InstallOptions,
        plannedCommands: [PlannedCommand],
        callbacks: PipelineCallbacks
    ) async -> PipelineResult {
        logger.resetClock()
        logger.info(
            .preflight,
            "Запуск конвейера установки AsiWin в режиме \(options.mode.rawValue) (профиль=\(options.bootProfile.rawValue), WIN_FLAGS=\(options.resolvedWinFlagsHex), команд: \(plannedCommands.count))"
        )

        // Mandatory HASE gate: validate every planned command before executing anything
        for cmd in plannedCommands {
            guard SafetyPolicy.validateCommandSafety(cmd) else {
                let err = "SafetyPolicy заблокировала небезопасную команду на этапе \(cmd.stage.rawValue): \(cmd.renderedCommandLine)"
                logger.error(cmd.stage, err, exitCode: 126)
                callbacks.onStageUpdate(cmd.stage, .failed, 0.0, "Заблокировано SafetyPolicy", 0)
                return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
            }
        }
        logger.assertLog(.preflight, "SafetyPolicy: все \(plannedCommands.count) запланированных команд прошли проверку безопасности.")

        switch options.mode {
        case .dryRun:
            return await executeDryRun(
                hardware: hardware,
                image: image,
                plan: plan,
                assets: assets,
                options: options,
                plannedCommands: plannedCommands,
                callbacks: callbacks
            )
        case .live:
            return await executeLive(
                hardware: hardware,
                image: image,
                plan: plan,
                assets: assets,
                options: options,
                plannedCommands: plannedCommands,
                callbacks: callbacks
            )
        }
    }

    // MARK: - Safe Dry-Run Execution (Zero Disk Mutation)

    private func executeDryRun(
        hardware: HardwareSnapshot?,
        image: WindowsImageInfo?,
        plan: PartitionPlan?,
        assets: AssetInventory?,
        options: InstallOptions,
        plannedCommands: [PlannedCommand],
        callbacks: PipelineCallbacks
    ) async -> PipelineResult {
        let stages = PipelineStage.allCases
        let totalStages = Double(stages.count)

        for (stageIdx, stage) in stages.enumerated() {
            if Task.isCancelled {
                logger.warn(stage, "Операция отменена пользователем на этапе \(stage.shortTitle).")
                callbacks.onStageUpdate(stage, .warning, 0.0, "Отменено", nil)
                return PipelineResult(succeeded: false, cancelled: true, errorMessage: "Установка отменена пользователем.")
            }

            let stageStartNs = DispatchTime.now().uptimeNanoseconds
            let baseOverall = Double(stageIdx) / totalStages
            callbacks.onStageUpdate(stage, .running, 0.05, "Выполняется (Dry-Run)…", nil)
            callbacks.onOverallProgress(baseOverall + 0.02, "Этап \(stage.stepNumber)/6: \(stage.title)")
            logger.info(stage, "▶ Старт этапа \(stage.stepNumber)/6: \(stage.title) [DRY-RUN]")

            let stageCommands = plannedCommands.filter { $0.stage == stage }
            let subStepCount = max(stageCommands.count, 1)

            // Real read-only assertions & probes per stage
            switch stage {
            case .preflight:
                if let hw = hardware {
                    logger.trace(stage, "Host=\(hw.modelIdentifier) SoC=\(hw.socProfile.socId) RAM=\(ByteFormat.gib(hw.ramBytes)) macOS=\(hw.macOSVersion)")
                }
                let accountErrors = WindowsAccountValidator.validate(options.windowsSetupConfig)
                guard accountErrors.isEmpty else {
                    let msg = "Ошибка параметров учётной записи Windows: \(accountErrors.map(\.message).joined(separator: "; "))"
                    logger.error(stage, msg)
                    callbacks.onStageUpdate(stage, .failed, 0.0, msg, nil)
                    return PipelineResult(succeeded: false, cancelled: false, errorMessage: msg)
                }
                if let plan = plan {
                    let reserveOK = plan.macOSRemainingFreeBytes >= PartitionPlan.minMacOSFreeReserveBytes
                    guard reserveOK else {
                        let msg = "Нарушение резерва macOS: \(ByteFormat.gib(plan.macOSRemainingFreeBytes)) < 25.0 ГБ"
                        logger.error(stage, msg)
                        callbacks.onStageUpdate(stage, .failed, 0.0, msg, nil)
                        return PipelineResult(succeeded: false, cancelled: false, errorMessage: msg)
                    }
                    logger.assertLog(
                        stage,
                        "APFS floor OK: macOS сохранит \(ByteFormat.gib(plan.macOSRemainingFreeBytes)) свободно (>= 25.0 ГБ)."
                    )
                }

            case .partition:
                if let plan = plan {
                    let espMiB = plan.winEspBytes / SafetyPolicy.mibBytes
                    let vaultMiB = plan.el2VaultBytes / SafetyPolicy.mibBytes
                    logger.info(
                        stage,
                        "[DRY-RUN] План Two-Stage GPT (\(plan.targetVolumeName)): \(plan.apfsPhysicalStore) \(ByteFormat.gib(plan.currentContainerBytes)) -> \(ByteFormat.gib(plan.targetMacOSContainerBytes)) + \(plan.stagingVolumeName) \(ByteFormat.gib(plan.stagingBytes)) (\(plan.stagingFormat)) + WINESP \(espMiB) МБ (EFI) + \(plan.el2VaultVolumeName) \(vaultMiB) МБ (raw vault) + WIN11 \(ByteFormat.gib(plan.win11Bytes)) (4Kn NTFS в WinPE) + \(plan.stubOsVolumeName) \(ByteFormat.gib(plan.stubOsBytes)) (\(plan.stubOsFormat)). После авто-возврата macOS: \(ByteFormat.gib(plan.macOSFreeAfterReclaimBytes)) свободно."
                    )
                }

            case .deployImage:
                if let img = image {
                    logger.info(
                        stage,
                        "[DRY-RUN] Источник: \(img.fileName) [\(img.kind.rawValue)] sha256:\(img.sha256Prefix ?? "n/a") arm64=\(img.isARM64Verified) uiLang=\(img.detectedUILanguage ?? "unknown")"
                    )
                }

            case .injectDrivers:
                if options.extractMacFirmware {
                    let probeSummary = await Task.detached(priority: .utility) { () -> String in
                        let id = VendorFirmwareExtractor.probeLiveIODeviceTree()
                        let disc = VendorFirmwareExtractor.discoverLocalFirmware(identity: id)
                        return "board=\(id.boardId) (\(id.hwModel)), wlan=\(id.wlanBoardCodename) sku=\(id.antennaSku.isEmpty ? "base" : id.antennaSku), wifiSet=\(disc.hasCompleteWifiSet), tpmtfw=\(disc.hasTrackpadFirmware)"
                    }.value
                    logger.assertLog(stage, "[DRY-RUN] Локальный IODeviceTree vendorfw probe (0 записей): \(probeSummary)")
                }

            case .stageBootStub:
                if let bootPath = assets?.bootBinPath {
                    let validation = await Task.detached(priority: .utility) {
                        ImageInspector.validateBootBin(at: URL(fileURLWithPath: bootPath))
                    }.value
                    if validation.isValid {
                        logger.assertLog(stage, "Верификация загрузчика: \(validation.summary)")
                    } else {
                        logger.warn(stage, "Предупреждение загрузчика: \(validation.summary)")
                    }
                }
                if let plan = plan {
                    // In-memory validation of ASIWIN_DEPLOY.json v3, boot.cfg, boot_slots.json, ASIVAULT header,
                    // AsiWinHealthSvc.ps1, StubOS SystemVersion.plist, setup_1tr.sh, ASIWIN_INSTALL_STATE.json & LaunchDaemon plist
                    // (0 disk writes in Dry-Run!)
                    let state = StagingReclaimManager.makeInstallState(hardware: hardware, plan: plan, options: options)
                    let deployManifest = Phase2DeployGenerator.makeDeployManifest(
                        hardware: hardware,
                        image: image,
                        options: options
                    )
                    let bootCfgSpec = BootConfigGenerator.makeBootConfigSpec(
                        hardware: hardware,
                        options: options,
                        vaultGuid: Phase2DeployGenerator.placeholderVaultGuid
                    )
                    let bootCfgText = BootConfigGenerator.renderBootCfg(bootCfgSpec)
                    let bootSlots = BootConfigGenerator.makeBootSlotsManifest(
                        profile: options.bootProfile,
                        bootBinSourceURL: assets?.bootBinPath.map { URL(fileURLWithPath: $0) }
                    )
                    let vaultHdr = BootConfigGenerator.renderInitialVaultHeader(
                        socId: bootCfgSpec.socId,
                        boardId: bootCfgSpec.boardId
                    )
                    let vaultOk = BootConfigGenerator.verifyVaultHeader(vaultHdr)
                    let healthSvc = Phase2DeployGenerator.renderHealthServiceScript(manifest: deployManifest, state: state)
                    let socId = hardware?.socProfile.socId
                    let bootBinName = hardware?.socProfile.bootBinName ?? StubOSManager.bootBinName(forSocId: socId)
                    let bootMd5 = assets?.bootBinPath.flatMap { try? StubOSManager.computeBootBinDigests(at: URL(fileURLWithPath: $0)).md5 }
                    let setup1TR = StubOSManager.render1TRSetupScript(
                        bootBinName: bootBinName,
                        socId: socId,
                        winFlagsHex: options.resolvedWinFlagsHex,
                        expectedBootBinMd5: bootMd5
                    )
                    let stubSafety = StubOSManager.evaluateMacOSStubSafety(
                        macOSVersion: hardware?.macOSVersion ?? "15.2",
                        confirmRealVolumeGroup: options.confirmRealMacOSVolumeGroup
                    )
                    let sysVerOk: Bool
                    if stubSafety.hollowStubAllowed {
                        if let sysVerXML = try? StubOSManager.renderSystemVersionPlist(
                            macOSVersion: hardware?.macOSVersion ?? "15.2",
                            macOSBuild: hardware?.macOSBuild ?? "24C101"
                        ),
                           let sysVerData = sysVerXML.data(using: .utf8),
                           let _ = try? PropertyListSerialization.propertyList(from: sysVerData, options: [], format: nil) as? [String: Any] {
                            sysVerOk = true
                        } else {
                            sysVerOk = false
                        }
                    } else {
                        sysVerOk = true // macOS 26+: hollow SystemVersion.plist intentionally skipped
                    }
                    let setup1TROk = (setup1TR.contains("-v \"${STUB_VOL}\"") || setup1TR.contains("-v /Volumes/AsiWin")) &&
                        setup1TR.contains("STUB_VOL=\"/Volumes/AsiWin\"") &&
                        !setup1TR.contains("-v /Volumes/WIN11") &&
                        !setup1TR.contains("shasum") &&
                        !setup1TR.contains("awk")
                    let parsedCfg = BootConfigGenerator.parseBootCfg(bootCfgText)
                    if let stateJSON = try? StagingReclaimManager.renderInstallStateJSON(state),
                       let deployJSON = try? Phase2DeployGenerator.renderDeployManifestJSON(deployManifest),
                       let _ = try? BootConfigGenerator.renderBootSlotsJSON(bootSlots),
                       parsedCfg["profile"] == options.bootProfile.rawValue,
                       vaultOk,
                       healthSvc.contains("health_report.json"),
                       sysVerOk,
                       setup1TROk,
                       let daemonXML = try? StagingReclaimManager.renderLaunchDaemonPlist(),
                       let daemonData = daemonXML.data(using: .utf8),
                       let _ = try? PropertyListSerialization.propertyList(from: daemonData, options: [], format: nil) as? [String: Any] {
                        // Extra password-redaction assertion in Dry-Run
                        let rawPwd = options.windowsSetupConfig.password.rawValue
                        let pwdLeaked = !rawPwd.isEmpty && (deployJSON.contains(rawPwd) || stateJSON.contains(rawPwd))
                        if pwdLeaked {
                            let err = "Критическая ошибка безопасности: обнаружена утечка пароля в JSON-манифест!"
                            logger.error(stage, err)
                            callbacks.onStageUpdate(stage, .failed, 0.0, err, nil)
                            return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
                        }
                        let stubModeNote = stubSafety.hollowStubAllowed ? "AsiWin APFS Stub OS" : "macOS 26+ RecoveryApp Mach-O CTXR"
                        logger.assertLog(
                            stage,
                            "[DRY-RUN] Проверены в памяти ASIWIN_DEPLOY.json v3, boot.cfg (\(options.bootProfile.rawValue)), boot_slots.json (A/B), ASIVAULT CRC32, AsiWinHealthSvc.ps1, \(stubModeNote), ASIWIN_INSTALL_STATE.json и LaunchDaemon \(StagingReclaimManager.launchDaemonLabel) (0 записей на диск)."
                        )
                    } else {
                        logger.warn(stage, "[DRY-RUN] Не удалось проверить генерацию артефактов Phase-2 / StubOS / EL2 в памяти.")
                    }
                }

            case .verify:
                logger.assertLog(stage, "Dry-Run верификация: 0 записей на физический SSD, защищённые пути и ASIWIN_EL2_VAULT не затронуты.")
            }

            // Log every planned command transparently with [DRY-RUN]
            for (cmdIdx, cmd) in stageCommands.enumerated() {
                if Task.isCancelled {
                    logger.warn(stage, "Отменено пользователем.")
                    callbacks.onStageUpdate(stage, .warning, Double(cmdIdx) / Double(subStepCount), "Отменено", nil)
                    return PipelineResult(succeeded: false, cancelled: true, errorMessage: "Установка отменена пользователем.")
                }

                logger.cmd(stage, "[DRY-RUN] \(cmd.description)", command: cmd.renderedCommandLine)
                logger.stdout(stage, "[DRY-RUN] OK (симуляция): \(cmd.executable)")

                if dryRunStepDelayMs > 0 {
                    try? await Task.sleep(nanoseconds: dryRunStepDelayMs * 1_000_000)
                }

                let stageFrac = Double(cmdIdx + 1) / Double(subStepCount)
                callbacks.onStageUpdate(stage, .running, min(0.95, stageFrac), cmd.description, nil)
                callbacks.onOverallProgress(
                    min(0.99, (Double(stageIdx) + stageFrac) / totalStages),
                    "Этап \(stage.stepNumber)/6: \(cmd.description)"
                )
            }

            if dryRunStepDelayMs > 0 && stageCommands.isEmpty {
                try? await Task.sleep(nanoseconds: dryRunStepDelayMs * 1_000_000)
            }

            let elapsedMs = Int64((DispatchTime.now().uptimeNanoseconds - stageStartNs) / 1_000_000)
            callbacks.onStageUpdate(stage, .succeeded, 1.0, "Завершено (Dry-Run)", elapsedMs)
            callbacks.onOverallProgress(Double(stageIdx + 1) / totalStages, "Этап \(stage.stepNumber)/6 завершён")
            logger.info(stage, "✓ Этап \(stage.stepNumber)/6 завершён за \(elapsedMs) мс [DRY-RUN]")
        }

        logger.assertLog(.verify, "Dry-Run успешно завершён: все 6 этапов проверены, система готова к реальной установке.")
        callbacks.onOverallProgress(1.0, "Симуляция (Dry-Run) успешно завершена")
        return PipelineResult(succeeded: true, cancelled: false)
    }

    // MARK: - Live Privileged Execution (macOS Administrator Privileges)

    private func executeLive(
        hardware: HardwareSnapshot?,
        image: WindowsImageInfo?,
        plan: PartitionPlan?,
        assets: AssetInventory?,
        options: InstallOptions,
        plannedCommands: [PlannedCommand],
        callbacks: PipelineCallbacks
    ) async -> PipelineResult {
        guard let plan else {
            let err = "Отсутствует план разметки для боевого режима (Live)."
            logger.error(.preflight, err)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
        }
        guard plan.macOSRemainingFreeBytes >= PartitionPlan.minMacOSFreeReserveBytes else {
            let err = "Отказ Live-запуска: остаток свободного места macOS ниже 25 ГБ."
            logger.error(.preflight, err)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
        }
        let accountErrors = WindowsAccountValidator.validate(options.windowsSetupConfig)
        guard accountErrors.isEmpty else {
            let err = "Отказ Live-запуска: некорректные параметры учётной записи Windows (\(accountErrors.map(\.message).joined(separator: "; ")))."
            logger.error(.preflight, err)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
        }

        // Materialize LaunchDaemon/Agent plists, reclaim helper scripts, Phase-2 deploy files, boot.cfg, boot_slots.json,
        // ASIVAULT 4096B header, AsiWin Stub OS / RecoveryApp metadata, and locally extracted host vendorfw.
        let stageMetaDir = URL(fileURLWithPath: "/tmp/asiwin-stage-meta", isDirectory: true)
        let liveIdentity = await Task.detached(priority: .utility) {
            VendorFirmwareExtractor.probeLiveIODeviceTree()
        }.value

        if options.extractMacFirmware && !(assets?.firmwarePackValid == true) {
            let vendorOutDir = stageMetaDir.appendingPathComponent("vendorfw", isDirectory: true)
            do {
                let fwManifest = try VendorFirmwareExtractor.extractLocalVendorFirmware(
                    identity: liveIdentity,
                    to: vendorOutDir,
                    dryRun: false
                )
                logger.info(
                    .injectDrivers,
                    "Локально извлечён vendorfw host Mac (\(liveIdentity.boardId)/\(liveIdentity.wlanBoardCodename)-\(liveIdentity.antennaSku)): файлов \(fwManifest.files.count)"
                )
            } catch {
                logger.warn(.injectDrivers, "Локальное извлечение vendorfw завершилось с предупреждением: \(error.localizedDescription)")
                try? FileManager.default.createDirectory(at: vendorOutDir, withIntermediateDirectories: true)
            }
        }

        let bootBinURL = assets?.bootBinPath.map { URL(fileURLWithPath: $0) }
        do {
            let artifacts = try StagingReclaimManager.installSupportArtifacts(
                hardware: hardware,
                plan: plan,
                options: options,
                image: image,
                identity: liveIdentity,
                bootBinSourceURL: bootBinURL,
                stagingMetaDirectory: stageMetaDir
            )
            logger.info(
                .stageBootStub,
                "Подготовлены артефакты Phase-2, boot.cfg, A/B слотов, ASIVAULT, Stub OS и LaunchDaemon авто-возврата \(plan.stagingVolumeName): \(artifacts.deployManifestURL.path), \(artifacts.launchDaemonPlistMetaURL.path)"
            )
        } catch {
            let err = "Не удалось подготовить артефакты Phase-2 / Stub OS / авто-очистки \(plan.stagingVolumeName): \(error.localizedDescription)"
            logger.error(.preflight, err)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
        }

        let runId = UUID().uuidString
        let scriptURL = URL(fileURLWithPath: "/tmp/asiwin-live-\(runId).sh")
        let liveLogURL = URL(fileURLWithPath: "/tmp/asiwin-live-\(runId).log")
        let cancelURL = URL(fileURLWithPath: "/tmp/asiwin-live-\(runId).cancel")
        let physicalDisk = HardwareInspector.baseWholeDisk(from: plan.apfsPhysicalStore)
        let launchAgentPlistPath = StagingReclaimManager.launchAgentPlistURL().path
        let reclaimScriptPath = StagingReclaimManager.reclaimScriptURL().path
        let bootBinName = hardware?.socProfile.bootBinName ?? StubOSManager.bootBinName(forSocId: hardware?.socProfile.socId)
        let bootBinPath = assets?.bootBinPath ?? "/Volumes/w11-dev/images/\(bootBinName)"
        let scriptContent = Self.renderPrivilegedScript(
            plannedCommands: plannedCommands,
            options: options,
            liveLogPath: liveLogURL.path,
            cancelFilePath: cancelURL.path,
            physicalDisk: physicalDisk,
            apfsPhysicalStore: plan.apfsPhysicalStore,
            launchAgentPlistPath: launchAgentPlistPath,
            reclaimScriptPath: reclaimScriptPath,
            stagingMetaDirectory: stageMetaDir.path,
            bootBinSourcePath: bootBinPath,
            bootBinName: bootBinName,
            wimlibPath: hardware?.wimlibPath,
            signedDriversDir: assets?.signedDriversDir,
            macOSVersion: hardware?.macOSVersion,
            stagingVolumeName: plan.stagingVolumeName
        )

        do {
            try Data().write(to: liveLogURL, options: .atomic)
            try FileManager.default.setAttributes([.posixPermissions: 0o644], ofItemAtPath: liveLogURL.path)
            try scriptContent.write(to: scriptURL, atomically: true, encoding: .utf8)
            try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: scriptURL.path)
        } catch {
            let err = "Не удалось создать временный скрипт установки: \(error.localizedDescription)"
            logger.error(.preflight, err)
            try? FileManager.default.removeItem(at: scriptURL)
            try? FileManager.default.removeItem(at: liveLogURL)
            try? FileManager.default.removeItem(at: cancelURL)
            try? FileManager.default.removeItem(at: stageMetaDir)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
        }

        defer {
            let logsDir = FileManager.default.homeDirectoryForCurrentUser
                .appendingPathComponent("Library/Logs/AsiWinInstaller", isDirectory: true)
            try? FileManager.default.createDirectory(at: logsDir, withIntermediateDirectories: true)
            let persistedLog = logsDir.appendingPathComponent("last-live-install.log")
            if let data = try? Data(contentsOf: liveLogURL), !data.isEmpty {
                try? data.write(to: persistedLog, options: .atomic)
            }
            try? FileManager.default.removeItem(at: scriptURL)
            try? FileManager.default.removeItem(at: liveLogURL)
            try? FileManager.default.removeItem(at: cancelURL)
            try? FileManager.default.removeItem(at: stageMetaDir)
        }

        logger.info(.preflight, "Сформирован проверенный privileged-скрипт: \(scriptURL.path) (live-лог: \(liveLogURL.path))")
        let promptText = "AsiWin Installer требуются права администратора macOS для безопасной разметки диска и установки Windows 11 ARM64."
        let appleScript = "do shell script \"'\(scriptURL.path)' >/dev/null 2>&1\" with prompt \"\(promptText)\" with administrator privileges"
        logger.cmd(.preflight, "Запрос прав администратора macOS", command: "/usr/bin/osascript -e 'do shell script \"\(scriptURL.path)\" with administrator privileges'")

        callbacks.onStageUpdate(.preflight, .running, 0.1, "Запрос прав администратора (Touch ID / пароль)…", nil)
        callbacks.onOverallProgress(0.05, "Ожидание подтверждения администратора macOS…")

        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
        process.arguments = ["-e", appleScript]

        let outPipe = Pipe()
        let errPipe = Pipe()
        process.standardOutput = outPipe
        process.standardError = errPipe

        let stages = PipelineStage.allCases
        final class LiveState: @unchecked Sendable {
            private let lock = NSLock()
            private var currentStage: PipelineStage = .preflight
            private var currentStageIndex: Int = 0
            private var stageStartNs: UInt64 = DispatchTime.now().uptimeNanoseconds
            private var lastErrorLine: String? = nil
            private var lastOutputLine: String? = nil
            private var receivedAnyLiveLine: Bool = false
            private var rollbackStarted: Bool = false
            private var rollbackCompleted: Bool = false

            func transition(to nextStage: PipelineStage, index: Int) -> (prev: PipelineStage, prevStartNs: UInt64, changed: Bool) {
                lock.lock()
                defer { lock.unlock() }
                let prev = currentStage
                let prevStart = stageStartNs
                let changed = (prev != nextStage) || !receivedAnyLiveLine
                receivedAnyLiveLine = true
                currentStage = nextStage
                currentStageIndex = index
                if prev != nextStage {
                    stageStartNs = DispatchTime.now().uptimeNanoseconds
                }
                return (prev, prevStart, changed)
            }

            func markRollback(started: Bool, completed: Bool) -> PipelineStage {
                lock.lock()
                defer { lock.unlock() }
                receivedAnyLiveLine = true
                if started { rollbackStarted = true }
                if completed { rollbackCompleted = true }
                return currentStage
            }

            func recordOutput(isError: Bool, line: String) -> (stage: PipelineStage, index: Int) {
                lock.lock()
                defer { lock.unlock() }
                receivedAnyLiveLine = true
                if isError || line.localizedCaseInsensitiveContains("error") ||
                    line.localizedCaseInsensitiveContains("failed") ||
                    line.localizedCaseInsensitiveContains("fatal") ||
                    line.localizedCaseInsensitiveContains("safety refusal") ||
                    line.localizedCaseInsensitiveContains("no such file") ||
                    line.localizedCaseInsensitiveContains("permission denied") ||
                    line.localizedCaseInsensitiveContains("read-only") {
                    lastErrorLine = line
                }
                if !line.hasPrefix("@@") && !line.hasPrefix("[CMD]") && !line.hasPrefix("[ROLLBACK]") && !line.hasPrefix("[CANCEL]") {
                    lastOutputLine = line
                }
                return (currentStage, currentStageIndex)
            }

            func hasReceivedLiveOutput() -> Bool {
                lock.lock()
                defer { lock.unlock() }
                return receivedAnyLiveLine
            }

            func snapshot() -> (stage: PipelineStage, durationMs: Int64, lastError: String?, rollbackStarted: Bool, rollbackCompleted: Bool) {
                lock.lock()
                defer { lock.unlock() }
                let dur = Int64((DispatchTime.now().uptimeNanoseconds - stageStartNs) / 1_000_000)
                return (currentStage, dur, lastErrorLine ?? lastOutputLine, rollbackStarted, rollbackCompleted)
            }
        }
        let state = LiveState()

        let parsePercentProgress: @Sendable (String) -> Double? = { text in
            guard let range = text.range(of: #"\(\s*(\d{1,3}(?:\.\d+)?)\s*/\s*100%\)"#, options: .regularExpression) else {
                return nil
            }
            let matched = String(text[range])
            let digits = matched
                .replacingOccurrences(of: "(", with: "")
                .components(separatedBy: "/").first?
                .trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            guard let value = Double(digits), value >= 0.0, value <= 100.0 else { return nil }
            return value
        }

        let handleOutputLine: @Sendable (String, Bool) -> Void = { [logger] line, isError in
            let trimmed = line.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else { return }

            if trimmed == "@@ROLLBACK_START@@" {
                let cur = state.markRollback(started: true, completed: false)
                let curIdx = stages.firstIndex(of: cur) ?? 0
                callbacks.onStageUpdate(cur, .warning, 0.5, "Автоматический откат разделов и возврат места в macOS…", nil)
                callbacks.onOverallProgress(max(0.10, Double(curIdx) / Double(stages.count)), "Автоматический откат: удаление временных разделов и возврат места в macOS…")
                logger.warn(cur, "↩ Запущен автоматический откат разделов и возврат места в macOS…")
                return
            }

            if trimmed == "@@ROLLBACK_DONE@@" {
                let cur = state.markRollback(started: true, completed: true)
                callbacks.onStageUpdate(cur, .warning, 1.0, "Откат завершён — место возвращено в macOS", nil)
                logger.assertLog(cur, "✓ Автоматический откат завершён: временные разделы удалены, APFS расширен обратно.")
                return
            }

            if trimmed.hasPrefix("@@STAGE:") && trimmed.hasSuffix("@@") {
                let raw = String(trimmed.dropFirst("@@STAGE:".count).dropLast(2))
                if let nextStage = PipelineStage(rawValue: raw) {
                    let idx = stages.firstIndex(of: nextStage) ?? 0
                    let (prevStage, prevStart, _) = state.transition(to: nextStage, index: idx)

                    if prevStage != nextStage {
                        let dur = Int64((DispatchTime.now().uptimeNanoseconds - prevStart) / 1_000_000)
                        callbacks.onStageUpdate(prevStage, .succeeded, 1.0, "Выполнено", dur)
                    }
                    let baseOverall = max(0.08, Double(idx) / Double(stages.count))
                    callbacks.onStageUpdate(nextStage, .running, 0.10, "Выполняется…", nil)
                    callbacks.onOverallProgress(baseOverall, "Этап \(nextStage.stepNumber)/6: \(nextStage.title)")
                    logger.info(nextStage, "▶ Live этап \(nextStage.stepNumber)/6: \(nextStage.title)")
                    return
                }
            }

            if trimmed == "@@DONE@@" {
                return
            }

            if trimmed.hasPrefix("[ROLLBACK] ") || trimmed.hasPrefix("[CANCEL] ") {
                let (cur, _) = state.recordOutput(isError: false, line: trimmed)
                callbacks.onOverallProgress(0.5, trimmed)
                logger.warn(cur, trimmed)
                return
            }

            if trimmed.hasPrefix("[CMD] ") {
                let desc = String(trimmed.dropFirst("[CMD] ".count))
                let (cur, idx) = state.recordOutput(isError: false, line: trimmed)
                let stageBase = Double(idx) / Double(stages.count)
                callbacks.onStageUpdate(cur, .running, 0.35, desc, nil)
                callbacks.onOverallProgress(max(0.10, min(0.96, stageBase + 0.04)), "Этап \(cur.stepNumber)/6: \(desc)")
                logger.cmd(cur, desc, command: desc)
                return
            }

            if let pct = parsePercentProgress(trimmed) {
                let (cur, idx) = state.recordOutput(isError: false, line: trimmed)
                let frac = max(0.05, min(0.99, pct / 100.0))
                let overall = (Double(idx) + frac) / Double(stages.count)
                let pctInt = Int(pct.rounded())
                callbacks.onStageUpdate(cur, .running, frac, "Развёртывание образа: \(pctInt)%…", nil)
                callbacks.onOverallProgress(min(0.98, overall), "Этап \(cur.stepNumber)/6: Развёртывание Windows 11 (\(pctInt)%)…")
                logger.stdout(cur, trimmed)
                return
            }

            let (cur, _) = state.recordOutput(isError: isError, line: trimmed)
            if isError {
                logger.stderr(cur, trimmed)
            } else {
                logger.stdout(cur, trimmed)
            }
        }

        var liveLogOffset: UInt64 = 0
        var liveLogCarry = ""
        let drainLiveLog: (Bool) -> Void = { flushTail in
            guard let fh = FileHandle(forReadingAtPath: liveLogURL.path) else { return }
            defer { try? fh.close() }
            do {
                try fh.seek(toOffset: liveLogOffset)
                let chunk = try fh.readToEnd() ?? Data()
                if !chunk.isEmpty {
                    liveLogOffset += UInt64(chunk.count)
                    let text = String(decoding: chunk, as: UTF8.self)
                    liveLogCarry += text
                    let normalized = liveLogCarry.replacingOccurrences(of: "\r\n", with: "\n").replacingOccurrences(of: "\r", with: "\n")
                    let endsWithNewline = normalized.hasSuffix("\n")
                    var parts = normalized.components(separatedBy: "\n")
                    if !endsWithNewline {
                        liveLogCarry = parts.popLast() ?? ""
                    } else {
                        liveLogCarry = ""
                    }
                    for line in parts where !line.isEmpty {
                        handleOutputLine(line, false)
                    }
                }
                if flushTail && !liveLogCarry.isEmpty {
                    handleOutputLine(liveLogCarry, false)
                    liveLogCarry = ""
                }
            } catch {
                // Ignore transient EOF/read race while privileged process writes
            }
        }

        final class PipeAccumulator: @unchecked Sendable {
            private let lock = NSLock()
            private var buffer = Data()
            func append(_ data: Data) {
                lock.lock()
                buffer.append(data)
                lock.unlock()
            }
            func takeAll() -> String {
                lock.lock()
                let copy = buffer
                buffer.removeAll(keepingCapacity: false)
                lock.unlock()
                return String(decoding: copy, as: UTF8.self)
            }
        }
        let errAccum = PipeAccumulator()

        outPipe.fileHandleForReading.readabilityHandler = { fh in
            let data = fh.availableData
            guard !data.isEmpty, let text = String(data: data, encoding: .utf8) else { return }
            for line in text.split(separator: "\n") {
                handleOutputLine(String(line), false)
            }
        }
        errPipe.fileHandleForReading.readabilityHandler = { fh in
            let data = fh.availableData
            guard !data.isEmpty else { return }
            errAccum.append(data)
            if let text = String(data: data, encoding: .utf8) {
                for line in text.split(separator: "\n") {
                    handleOutputLine(String(line), true)
                }
            }
        }

        do {
            try process.run()
        } catch {
            outPipe.fileHandleForReading.readabilityHandler = nil
            errPipe.fileHandleForReading.readabilityHandler = nil
            let err = "Не удалось запустить osascript: \(error.localizedDescription)"
            logger.error(.preflight, err)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
        }

        var userCancelRequested = false
        var cancelSignaledAt: DispatchTime? = nil

        while process.isRunning {
            drainLiveLog(false)
            if Task.isCancelled && !userCancelRequested {
                userCancelRequested = true
                if !state.hasReceivedLiveOutput() {
                    process.terminate()
                    break
                }
                try? Data("cancel\n".utf8).write(to: cancelURL, options: .atomic)
                cancelSignaledAt = DispatchTime.now()
                let snap = state.snapshot()
                logger.warn(snap.stage, "Запрошена отмена: отправлен сигнал автоматического отката разделов…")
                callbacks.onStageUpdate(snap.stage, .warning, 0.5, "Отмена: автоматический откат разделов…", nil)
                callbacks.onOverallProgress(0.5, "Отмена: возврат разделов и места в macOS…")
            }
            if let signaled = cancelSignaledAt {
                let waitedNs = DispatchTime.now().uptimeNanoseconds - signaled.uptimeNanoseconds
                if waitedNs > 180_000_000_000 {
                    logger.warn(.partition, "Таймаут ожидания авто-отката (180 с) — принудительное завершение osascript.")
                    process.terminate()
                    break
                }
                await Task.detached(priority: .utility) {
                    try? await Task.sleep(nanoseconds: 150_000_000)
                }.value
            } else {
                try? await Task.sleep(nanoseconds: 100_000_000)
            }
        }

        process.waitUntilExit()
        outPipe.fileHandleForReading.readabilityHandler = nil
        errPipe.fileHandleForReading.readabilityHandler = nil

        drainLiveLog(true)
        let remOut = outPipe.fileHandleForReading.readDataToEndOfFile()
        if !remOut.isEmpty {
            for line in String(decoding: remOut, as: UTF8.self).split(separator: "\n") {
                handleOutputLine(String(line), false)
            }
        }
        let remErr = errPipe.fileHandleForReading.readDataToEndOfFile()
        if !remErr.isEmpty {
            errAccum.append(remErr)
            for line in String(decoding: remErr, as: UTF8.self).split(separator: "\n") {
                handleOutputLine(String(line), true)
            }
        }

        let rc = process.terminationStatus
        let osascriptStderr = errAccum.takeAll()
        let finalSnap = state.snapshot()
        let finalStage = finalSnap.stage
        let finalDur = finalSnap.durationMs
        let lastErr = finalSnap.lastError

        if rc == 0 && !userCancelRequested {
            for stage in stages {
                callbacks.onStageUpdate(stage, .succeeded, 1.0, "Выполнено", stage == finalStage ? finalDur : nil)
            }
            callbacks.onOverallProgress(1.0, "Установка Windows 11 ARM64 завершена")
            logger.assertLog(.verify, "Live-установка завершена успешно (rc=0). Следующий шаг: 1TR kmutil configure-boot.")
            return PipelineResult(succeeded: true, cancelled: false)
        } else if userCancelRequested || osascriptStderr.contains("(-128)") || osascriptStderr.localizedCaseInsensitiveContains("User canceled") {
            let cancelMsg: String
            if finalSnap.rollbackCompleted {
                cancelMsg = "Установка отменена. Все созданные разделы автоматически удалены, место полностью возвращено в macOS."
            } else if finalSnap.rollbackStarted {
                cancelMsg = "Установка отменена (откат разделов был запущен; проверьте таблицу разделов на шаге «Диск»)."
            } else {
                cancelMsg = "Отменено пользователем до изменения диска — разделы macOS не затронуты."
            }
            logger.warn(finalStage, cancelMsg)
            callbacks.onStageUpdate(finalStage, .warning, 0.0, "Отменено (откат выполнен)", finalDur)
            return PipelineResult(succeeded: false, cancelled: true, errorMessage: cancelMsg)
        } else {
            let baseErr = lastErr ?? "Скрипт установки завершился с кодом \(rc) на этапе \(finalStage.shortTitle)."
            let errMsg = finalSnap.rollbackCompleted
                ? "\(baseErr) — Автоматический откат выполнен: созданные разделы удалены, место возвращено в macOS."
                : baseErr
            logger.error(finalStage, errMsg, exitCode: rc)
            let rollback = SafetyPolicy.buildRollbackGuidance(hardware: hardware, plan: plan)
            logger.warn(finalStage, "Сформирована инструкция безопасного отката (\(rollback.count) шагов).")
            callbacks.onStageUpdate(finalStage, .failed, 0.0, "Ошибка (rc=\(rc))", finalDur)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: errMsg)
        }
    }

    // MARK: - Privileged Bash Script Generator (Dynamic Slice Resolution, Deterministic Mount Wait, Fail-Closed GPT GUIDs, Case-Insensitive ISO WinPE Staging)

    private static func renderCommandForShell(_ cmd: PlannedCommand) -> String {
        let renderToken: (String) -> String = { arg in
            if arg == SafetyPolicy.dynamicTmpSliceToken {
                return "\"${ASIWIN_TMP_DEV}\""
            }
            if arg == SafetyPolicy.dynamicWinEspSliceToken {
                return "\"${ASIWIN_WINESP_DEV}\""
            }
            if arg == SafetyPolicy.dynamicEl2VaultSliceToken {
                return "\"${ASIWIN_VAULT_DEV}\""
            }
            if arg == SafetyPolicy.dynamicWin11SliceToken {
                return "\"${ASIWIN_WIN11_DEV}\""
            }
            if arg == SafetyPolicy.dynamicWin11RawDeviceToken {
                return "\"/dev/r${ASIWIN_WIN11_DEV}\""
            }
            if arg == "of=\(SafetyPolicy.dynamicWin11RawDeviceToken)" {
                return "\"of=/dev/r${ASIWIN_WIN11_DEV}\""
            }
            if arg.contains(" ") || arg.contains("'") || arg.contains("\"") || arg.contains("$") {
                return "'\(arg.replacingOccurrences(of: "'", with: "'\\''"))'"
            }
            return arg
        }
        return ([cmd.executable] + cmd.arguments).map(renderToken).joined(separator: " ")
    }

    public static func renderPrivilegedScript(
        plannedCommands: [PlannedCommand],
        options: InstallOptions,
        liveLogPath: String? = nil,
        cancelFilePath: String? = nil,
        physicalDisk: String? = nil,
        apfsPhysicalStore: String? = nil,
        launchAgentPlistPath: String? = nil,
        reclaimScriptPath: String? = nil,
        stagingMetaDirectory: String = "/tmp/asiwin-stage-meta",
        bootBinSourcePath: String? = nil,
        bootBinName: String = "asiwin-t8112-boot.bin",
        wimlibPath: String? = nil,
        signedDriversDir: String? = nil,
        macOSVersion: String? = nil,
        stagingVolumeName: String = PartitionPlan.stagingVolumeName
    ) -> String {
        let shQuote: (String) -> String = { raw in
            "'\(raw.replacingOccurrences(of: "'", with: "'\\''"))'"
        }
        let targetUid = "\(getuid())"
        let targetDisk = physicalDisk ?? "disk0"
        let hollowStubBlocked = StubOSManager.isHollowStubBlocked(macOSVersion: macOSVersion ?? "15.2")
        let hasVaultAddCommand = plannedCommands.contains {
            $0.executable == "/usr/sbin/diskutil" &&
            $0.arguments.first == "addPartition" &&
            $0.arguments.contains("%\(PartitionPlan.el2VaultGptTypeGuid)%")
        }
        let requireVaultGuid = options.provisionEl2Vault && hasVaultAddCommand

        var lines: [String] = [
            "#!/bin/bash",
            "set -euo pipefail",
            "exec </dev/null",
            "# AsiWin Installer Live Execution Script (PROFILE=\(options.bootProfile.rawValue), WIN_FLAGS=\(options.resolvedWinFlagsHex))"
        ]
        if let logPath = liveLogPath, !logPath.isEmpty {
            lines.append("exec >> \(shQuote(logPath)) 2>&1")
        }

        let enableAutoRollback = (physicalDisk != nil && apfsPhysicalStore != nil)
        lines.append("STAGE_META_DIR=\(shQuote(stagingMetaDirectory))")
        lines.append("BOOT_BIN_SRC=\(shQuote(bootBinSourcePath ?? ""))")
        lines.append("BOOT_BIN_NAME=\(shQuote(bootBinName))")
        lines.append("WIMLIB_BIN=\(shQuote(wimlibPath ?? ""))")
        lines.append("SIGNED_DRIVERS_DIR=\(shQuote(signedDriversDir ?? ""))")
        lines.append("STAGING_VOL_NAME=\(shQuote(stagingVolumeName))")
        lines.append("PROVISION_EL2_VAULT=\(requireVaultGuid ? "1" : "0")")
        lines.append("HOLLOW_STUB_BLOCKED=\(hollowStubBlocked ? "1" : "0")")
        lines.append("LAUNCH_DAEMON_PLIST=\(shQuote(StagingReclaimManager.launchDaemonPlistPath))")
        lines.append("PRIV_RECLAIM_SCRIPT=\(shQuote(StagingReclaimManager.privilegedReclaimScriptPath))")
        lines.append("USER_RECLAIM_SCRIPT=\(shQuote(reclaimScriptPath ?? ""))")
        lines.append("export ASIWIN_CONFIRM_REAL_MACOS_VG=\(options.confirmRealMacOSVolumeGroup ? "1" : "0")")
        lines.append("ASIWIN_TMP_DEV=\"\"")
        lines.append("ASIWIN_WINESP_DEV=\"\"")
        lines.append("ASIWIN_VAULT_DEV=\"\"")
        lines.append("ASIWIN_WIN11_DEV=\"\"")
        lines.append("ASIWIN_STUB_DEV=\"\"")
        lines.append("")
        lines.append("# Helper: deterministic wait for diskarbitrationd mount (eliminates async mount races!)")
        lines.append("asiwin_wait_mount() {")
        lines.append("  local dev=\"$1\"")
        lines.append("  local expected_mp=\"${2:-}\"")
        lines.append("  local max_tries=\"${3:-80}\"")
        lines.append("  local i cur_mp")
        lines.append("  for ((i=0; i<max_tries; i++)); do")
        lines.append("    if [[ -n \"$expected_mp\" && -d \"$expected_mp\" ]]; then")
        lines.append("      cur_mp=\"$(/usr/sbin/diskutil info \"$expected_mp\" 2>/dev/null | /usr/bin/awk -F':' '/Mount Point:/ {sub(/^[ \\t]+/, \"\", $2); print $2; exit}')\"")
        lines.append("      if [[ \"$cur_mp\" == \"$expected_mp\" ]]; then")
        lines.append("        return 0")
        lines.append("      fi")
        lines.append("    fi")
        lines.append("    if [[ -n \"$dev\" ]]; then")
        lines.append("      cur_mp=\"$(/usr/sbin/diskutil info \"$dev\" 2>/dev/null | /usr/bin/awk -F':' '/Mount Point:/ {sub(/^[ \\t]+/, \"\", $2); print $2; exit}')\"")
        lines.append("      if [[ -n \"$cur_mp\" && -d \"$cur_mp\" ]]; then")
        lines.append("        if [[ -z \"$expected_mp\" || \"$cur_mp\" == \"$expected_mp\" ]]; then")
        lines.append("          return 0")
        lines.append("        fi")
        lines.append("      fi")
        lines.append("      if (( i % 8 == 4 )); then")
        lines.append("        /usr/sbin/diskutil mount \"$dev\" >/dev/null 2>&1 || true")
        lines.append("      fi")
        lines.append("    fi")
        lines.append("    sleep 0.25")
        lines.append("  done")
        lines.append("  echo \"[MOUNT] FATAL: Timed out waiting for ${dev:-volume} to mount at ${expected_mp:-any mountpoint}.\" >&2")
        lines.append("  return 1")
        lines.append("}")
        lines.append("")
        lines.append("# Helper: resolve newly created GPT slice dynamically after diskutil addPartition (zero hardcoded slice numbers!)")
        lines.append("asiwin_resolve_new_slice() {")
        lines.append("  local disk=\"$1\"")
        lines.append("  local prev_slices=\"$2\"")
        lines.append("  local all_now slice found=\"\"")
        lines.append("  all_now=\"$(/usr/sbin/diskutil list \"$disk\" | /usr/bin/awk '/disk[0-9]+s[0-9]+$/ {print $NF}')\"")
        lines.append("  while IFS= read -r slice; do")
        lines.append("    [[ -z \"$slice\" ]] && continue")
        lines.append("    case \"$prev_slices\" in")
        lines.append("      *\" $slice \"*) continue ;;")
        lines.append("    esac")
        lines.append("    found=\"$slice\"")
        lines.append("    break")
        lines.append("  done <<< \"$all_now\"")
        lines.append("  if [[ -z \"$found\" ]]; then")
        lines.append("    echo \"[SLICE] FATAL: Could not detect newly created partition slice on $disk.\" >&2")
        lines.append("    return 1")
        lines.append("  fi")
        lines.append("  printf '%s' \"$found\"")
        lines.append("}")
        lines.append("")
        lines.append("# Helper: format newly created GPT EFI System Partition (C12A7328-...) as FAT32 WINESP & deterministically mount /Volumes/WINESP")
        lines.append("asiwin_format_and_mount_winesp() {")
        lines.append("  local winesp_slice=\"$1\"")
        lines.append("  if [[ -z \"$winesp_slice\" ]]; then")
        lines.append("    echo \"[WINESP] FATAL: Empty WINESP slice identifier.\" >&2")
        lines.append("    return 1")
        lines.append("  fi")
        lines.append("  /usr/sbin/diskutil unmount force \"$winesp_slice\" >/dev/null 2>&1 || true")
        lines.append("  /sbin/newfs_msdos -F 32 -v WINESP \"/dev/r${winesp_slice}\"")
        lines.append("  /usr/sbin/diskutil mount \"$winesp_slice\" >/dev/null 2>&1 || true")
        lines.append("  asiwin_wait_mount \"$winesp_slice\" \"/Volumes/WINESP\" 80")
        lines.append("  echo \"[WINESP] Formatted GPT EFI partition $winesp_slice as FAT32 WINESP and mounted /Volumes/WINESP.\"")
        lines.append("}")
        lines.append("")
        lines.append("# Helper: initialize 4096-byte ASIVAULT v1 header (magic + IEEE CRC32 + zeroed ping-pong epochs) onto raw ASIWIN_EL2_VAULT slice")
        lines.append("asiwin_init_el2_vault() {")
        lines.append("  local vault_slice=\"$1\"")
        lines.append("  local header_bin=\"$2\"")
        lines.append("  if [[ -z \"$vault_slice\" || ! -f \"$header_bin\" ]]; then")
        lines.append("    echo \"[VAULT] FATAL: Missing vault slice ($vault_slice) or header image ($header_bin).\" >&2")
        lines.append("    return 1")
        lines.append("  fi")
        lines.append("  /usr/sbin/diskutil unmount force \"$vault_slice\" >/dev/null 2>&1 || true")
        lines.append("  /bin/dd if=\"$header_bin\" of=\"/dev/r${vault_slice}\" bs=4096 count=1 conv=sync")
        lines.append("  echo \"[VAULT] Initialized 4096B ASIVAULT header on /dev/r${vault_slice} (raw, unmounted).\"")
        lines.append("}")
        lines.append("")
        lines.append("# Helper: case-insensitive ISO WinPE + BCD + boot.sdi (dual path) + install.{wim,esd} staging")
        lines.append("asiwin_stage_iso_winpe_files() {")
        lines.append("  local iso_root=\"/Volumes/ASIWIN_ISO\"")
        lines.append("  local esp_root=\"/Volumes/WINESP\"")
        lines.append("  local stage_root=\"/Volumes/${STAGING_VOL_NAME}/AsiWinStaging\"")
        lines.append("  local bootaa64_src bootsdi_src bcd_src bootwim_src install_src install_name")
        lines.append("  bootaa64_src=\"$(/usr/bin/find \"$iso_root\" -iname 'bootaa64.efi' -type f 2>/dev/null | /usr/bin/head -n 1)\"")
        lines.append("  bootsdi_src=\"$(/usr/bin/find \"$iso_root\" -iname 'boot.sdi' -type f 2>/dev/null | /usr/bin/head -n 1)\"")
        lines.append("  bcd_src=\"$(/usr/bin/find \"$iso_root\" -ipath '*/efi/microsoft/boot/bcd' -type f 2>/dev/null | /usr/bin/head -n 1)\"")
        lines.append("  bootwim_src=\"$(/usr/bin/find \"$iso_root\" -iname 'boot.wim' -type f 2>/dev/null | /usr/bin/head -n 1)\"")
        lines.append("  install_src=\"$(/usr/bin/find \"$iso_root\" -iname 'install.wim' -type f 2>/dev/null | /usr/bin/head -n 1)\"")
        lines.append("  install_name=\"install.wim\"")
        lines.append("  if [[ -z \"$install_src\" ]]; then")
        lines.append("    install_src=\"$(/usr/bin/find \"$iso_root\" -iname 'install.esd' -type f 2>/dev/null | /usr/bin/head -n 1)\"")
        lines.append("    install_name=\"install.esd\"")
        lines.append("  fi")
        lines.append("  if [[ -z \"$bootaa64_src\" || -z \"$bootsdi_src\" || -z \"$bootwim_src\" || -z \"$install_src\" ]]; then")
        lines.append("    echo \"[ISO] FATAL: Required ARM64 ISO files missing (bootaa64=${bootaa64_src:-?} boot.sdi=${bootsdi_src:-?} boot.wim=${bootwim_src:-?} install=${install_src:-?}).\" >&2")
        lines.append("    return 1")
        lines.append("  fi")
        lines.append("  /bin/cp \"$bootaa64_src\" \"$esp_root/EFI/Boot/bootaa64.efi\"")
        lines.append("  # Copy boot.sdi to BOTH \\boot\\boot.sdi (ISO BCD default) AND \\EFI\\Microsoft\\Boot\\boot.sdi (AsiWin Rescue BCD)")
        lines.append("  /bin/cp \"$bootsdi_src\" \"$esp_root/boot/boot.sdi\"")
        lines.append("  /bin/cp \"$bootsdi_src\" \"$esp_root/EFI/Microsoft/Boot/boot.sdi\"")
        lines.append("  if [[ -n \"$bcd_src\" ]]; then")
        lines.append("    /bin/cp \"$bcd_src\" \"$esp_root/EFI/Microsoft/Boot/BCD\"")
        lines.append("  fi")
        lines.append("  /bin/cp \"$bootwim_src\" \"$esp_root/sources/boot.wim\"")
        lines.append("  /bin/cp \"$install_src\" \"$stage_root/sources/$install_name\"")
        lines.append("  if [[ \"$install_name\" == \"install.esd\" ]]; then")
        lines.append("    for f in \"$STAGE_META_DIR/\(Phase2DeployGenerator.deployManifestFileName)\" \"$STAGE_META_DIR/\(Phase2DeployGenerator.phase2CmdScriptFileName)\"; do")
        lines.append("      [[ -f \"$f\" ]] && /usr/bin/sed -i '' 's/install\\.wim/install.esd/g' \"$f\"")
        lines.append("    done")
        lines.append("  fi")
        lines.append("  # Optional WinPE boot.wim customization (inject startnet.cmd + core drivers + test cert when wimlib-imagex is installed)")
        lines.append("  if [[ -n \"$WIMLIB_BIN\" && -x \"$WIMLIB_BIN\" ]]; then")
        lines.append("    local update_cmds=\"/tmp/asiwin-wim-update-$$.txt\"")
        lines.append("    : > \"$update_cmds\"")
        lines.append("    if [[ -f \"$STAGE_META_DIR/\(Phase2DeployGenerator.startnetCmdFileName)\" ]]; then")
        lines.append("      printf 'add %s /Windows/System32/startnet.cmd\\n' \"$STAGE_META_DIR/\(Phase2DeployGenerator.startnetCmdFileName)\" >> \"$update_cmds\"")
        lines.append("    fi")
        lines.append("    if [[ -n \"$SIGNED_DRIVERS_DIR\" && -d \"$SIGNED_DRIVERS_DIR\" ]]; then")
        lines.append("      for drv in AppleAns AppleInput MsHidKmdf; do")
        lines.append("        if [[ -d \"$SIGNED_DRIVERS_DIR/$drv\" ]]; then")
        lines.append("          printf 'add %s /AsiWin/Drivers/%s\\n' \"$SIGNED_DRIVERS_DIR/$drv\" \"$drv\" >> \"$update_cmds\"")
        lines.append("        fi")
        lines.append("      done")
        lines.append("      if [[ -f \"$SIGNED_DRIVERS_DIR/AsiWinTestCert.cer\" ]]; then")
        lines.append("        printf 'add %s /AsiWin/AsiWinTestCert.cer\\n' \"$SIGNED_DRIVERS_DIR/AsiWinTestCert.cer\" >> \"$update_cmds\"")
        lines.append("      fi")
        lines.append("    fi")
        lines.append("    if [[ -s \"$update_cmds\" ]]; then")
        lines.append("      \"$WIMLIB_BIN\" update \"$esp_root/sources/boot.wim\" 2 < \"$update_cmds\" || echo \"[ISO] WARN: wimlib boot.wim index 2 customization returned non-zero (continuing).\"")
        lines.append("    fi")
        lines.append("    /bin/rm -f \"$update_cmds\"")
        lines.append("  fi")
        lines.append("  echo \"[ISO] Staged WinPE + BCD + dual boot.sdi + $install_name cleanly.\"")
        lines.append("}")
        lines.append("")
        lines.append("# Helper: validate UUID format (fail-closed!)")
        lines.append("asiwin_is_valid_uuid() {")
        lines.append("  [[ \"$1\" =~ ^[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$ ]]")
        lines.append("}")
        lines.append("")
        lines.append("# Helper: FAIL-CLOSED capture & patch of live GPT Unique Partition GUIDs into ALL manifests, boot.cfg, HealthSvc & reclaim scripts (ZERO python3!)")
        lines.append("asiwin_capture_and_patch_gpt_guids() {")
        lines.append("  local meta_dir=\"$1\"")
        lines.append("  local guid_tmp guid_esp guid_vault guid_win11 guid_stub stub_phys")
        lines.append("  guid_tmp=\"$(/usr/sbin/diskutil info \"${ASIWIN_TMP_DEV:-/Volumes/${STAGING_VOL_NAME}}\" 2>/dev/null | /usr/bin/awk -F':' '/Disk \\/ Partition UUID:/ {sub(/^[ \\t]+/, \"\", $2); print toupper($2); exit}')\"")
        lines.append("  guid_esp=\"$(/usr/sbin/diskutil info \"${ASIWIN_WINESP_DEV:-/Volumes/WINESP}\" 2>/dev/null | /usr/bin/awk -F':' '/Disk \\/ Partition UUID:/ {sub(/^[ \\t]+/, \"\", $2); print toupper($2); exit}')\"")
        lines.append("  guid_win11=\"$(/usr/sbin/diskutil info \"${ASIWIN_WIN11_DEV:-/Volumes/WIN11}\" 2>/dev/null | /usr/bin/awk -F':' '/Disk \\/ Partition UUID:/ {sub(/^[ \\t]+/, \"\", $2); print toupper($2); exit}')\"")
        lines.append("  guid_vault=\"\"")
        lines.append("  if [[ -n \"$ASIWIN_VAULT_DEV\" ]]; then")
        lines.append("    guid_vault=\"$(/usr/sbin/diskutil info \"$ASIWIN_VAULT_DEV\" 2>/dev/null | /usr/bin/awk -F':' '/Disk \\/ Partition UUID:/ {sub(/^[ \\t]+/, \"\", $2); print toupper($2); exit}')\"")
        lines.append("  fi")
        lines.append("  guid_stub=\"\"")
        lines.append("  if [[ -n \"$ASIWIN_STUB_DEV\" ]]; then")
        lines.append("    guid_stub=\"$(/usr/sbin/diskutil info \"$ASIWIN_STUB_DEV\" 2>/dev/null | /usr/bin/awk -F':' '/Disk \\/ Partition UUID:/ {sub(/^[ \\t]+/, \"\", $2); print toupper($2); exit}')\"")
        lines.append("  elif [[ -d \"/Volumes/AsiWin\" ]]; then")
        lines.append("    stub_phys=\"$(/usr/sbin/diskutil info /Volumes/AsiWin 2>/dev/null | /usr/bin/awk -F':' '/APFS Physical Store:/ {sub(/^[ \\t]+/, \"\", $2); print $2; exit}')\"")
        lines.append("    if [[ -n \"$stub_phys\" ]]; then")
        lines.append("      guid_stub=\"$(/usr/sbin/diskutil info \"$stub_phys\" 2>/dev/null | /usr/bin/awk -F':' '/Disk \\/ Partition UUID:/ {sub(/^[ \\t]+/, \"\", $2); print toupper($2); exit}')\"")
        lines.append("    fi")
        lines.append("  fi")
        lines.append("  # FAIL CLOSED if any required GPT Unique Partition GUID is empty or malformed!")
        lines.append("  if ! asiwin_is_valid_uuid \"$guid_tmp\" || ! asiwin_is_valid_uuid \"$guid_esp\" || ! asiwin_is_valid_uuid \"$guid_win11\"; then")
        lines.append("    echo \"[GPT-GUID] FATAL: Fail-closed abort — invalid or missing GPT GUIDs (TMP=${guid_tmp:-EMPTY} ESP=${guid_esp:-EMPTY} WIN11=${guid_win11:-EMPTY}).\" >&2")
        lines.append("    return 1")
        lines.append("  fi")
        lines.append("  if [[ \"$PROVISION_EL2_VAULT\" -eq 1 ]] && ! asiwin_is_valid_uuid \"$guid_vault\"; then")
        lines.append("    echo \"[GPT-GUID] FATAL: Fail-closed abort — missing ASIWIN_EL2_VAULT GPT GUID (VAULT=${guid_vault:-EMPTY}).\" >&2")
        lines.append("    return 1")
        lines.append("  fi")
        lines.append("  for f in \\")
        lines.append("    \"$meta_dir/\(Phase2DeployGenerator.deployManifestFileName)\" \\")
        lines.append("    \"$meta_dir/\(Phase2DeployGenerator.phase2CmdScriptFileName)\" \\")
        lines.append("    \"$meta_dir/\(Phase2DeployGenerator.healthServiceScriptFileName)\" \\")
        lines.append("    \"$meta_dir/\(StagingReclaimManager.installStateFileName)\" \\")
        lines.append("    \"$meta_dir/\(BootConfigGenerator.bootCfgFileName)\" \\")
        lines.append("    \"$meta_dir/recovery/\(StubOSManager.recoveryInstallConfigFileName)\" \\")
        lines.append("    \"$meta_dir/\(StagingReclaimManager.reclaimScriptFileName)\" \\")
        lines.append("    \"$USER_RECLAIM_SCRIPT\"; do")
        lines.append("    [[ -n \"$f\" && -f \"$f\" ]] || continue")
        lines.append("    /usr/bin/sed -i '' \"s/\(Phase2DeployGenerator.placeholderWin11Guid)/$guid_win11/g\" \"$f\"")
        lines.append("    /usr/bin/sed -i '' \"s/\(Phase2DeployGenerator.placeholderWinEspGuid)/$guid_esp/g\" \"$f\"")
        lines.append("    /usr/bin/sed -i '' \"s/\(Phase2DeployGenerator.placeholderStagingGuid)/$guid_tmp/g\" \"$f\"")
        lines.append("    [[ -n \"$guid_vault\" ]] && /usr/bin/sed -i '' \"s/\(Phase2DeployGenerator.placeholderVaultGuid)/$guid_vault/g\" \"$f\"")
        lines.append("    [[ -n \"$guid_stub\" ]]  && /usr/bin/sed -i '' \"s/\(Phase2DeployGenerator.placeholderStubGuid)/$guid_stub/g\" \"$f\"")
        lines.append("  done")
        lines.append("  echo \"[GPT-GUID] Verified & patched live GUIDs: TMP=$guid_tmp ESP=$guid_esp VAULT=${guid_vault:-NONE} WIN11=$guid_win11 STUB=${guid_stub:-NONE}\"")
        lines.append("}")
        lines.append("")
        lines.append(StubOSManager.renderProvisioningShellFunction())

        if enableAutoRollback {
            lines.append("")
            lines.append("CANCEL_FILE=\(shQuote(cancelFilePath ?? ""))")
            lines.append("PHYSICAL_DISK=\(shQuote(physicalDisk ?? ""))")
            lines.append("APFS_STORE=\(shQuote(apfsPhysicalStore ?? ""))")
            lines.append("LAUNCH_AGENT_PLIST=\(shQuote(launchAgentPlistPath ?? ""))")
            lines.append("RECLAIM_SCRIPT=\(shQuote(reclaimScriptPath ?? ""))")
            lines.append("TARGET_UID=\(shQuote(targetUid))")
            lines.append("MUTATED_DISK=0")
            lines.append("INSTALL_SUCCEEDED=0")
            lines.append("ROLLBACK_DONE=0")
            lines.append("PRE_EXISTING_SLICES=\"\"")
            lines.append("")
            lines.append("# Helper: expand APFS container only when adjacent free space exists (prevents bogus Error -69519)")
            lines.append("asiwin_expand_apfs_if_possible() {")
            lines.append("  local store=\"$1\"")
            lines.append("  local lim_out cur_b max_b")
            lines.append("  lim_out=\"$(/usr/sbin/diskutil apfs resizeContainer \"$store\" limits 2>/dev/null || true)\"")
            lines.append("  cur_b=\"$(printf '%s\\n' \"$lim_out\" | /usr/bin/awk '/Current Container size:/ {for(i=1;i<=NF;i++) if($i~/^\\([0-9]+$/){gsub(/\\(/,\"\",$i); print $i; exit}}')\"")
            lines.append("  max_b=\"$(printf '%s\\n' \"$lim_out\" | /usr/bin/awk '/Maximum \\(constrained/ {for(i=1;i<=NF;i++) if($i~/^\\([0-9]+$/){gsub(/\\(/,\"\",$i); print $i; exit}}')\"")
            lines.append("  if [[ -n \"$cur_b\" && -n \"$max_b\" && \"$max_b\" -gt $((cur_b + 16777216)) ]]; then")
            lines.append("    /usr/sbin/diskutil apfs resizeContainer \"$store\" 0")
            lines.append("  else")
            lines.append("    echo \"[APFS] Контейнер $store уже занимает всё доступное смежное пространство (cur=${cur_b:-?}, max=${max_b:-?}).\"")
            lines.append("  fi")
            lines.append("}")
            lines.append("")
            lines.append("# Snapshot pre-existing partition slices BEFORE Stage 2 using ONLY built-in macOS tools")
            lines.append("PRE_EXISTING_SLICES=\" $(/usr/sbin/diskutil list \"$PHYSICAL_DISK\" | /usr/bin/awk '/disk[0-9]+s[0-9]+$/ {print $NF}' | /usr/bin/tr '\\n' ' ') \"")
            lines.append("")
            lines.append("asiwin_rollback_on_abort() {")
            lines.append("  local exit_rc=$?")
            lines.append("  trap - EXIT INT TERM HUP")
            lines.append("  # Always detach /Volumes/ASIWIN_ISO if still mounted on abort/failure!")
            lines.append("  if [[ -d \"/Volumes/ASIWIN_ISO\" ]]; then")
            lines.append("    /usr/bin/hdiutil detach -force \"/Volumes/ASIWIN_ISO\" >/dev/null 2>&1 || true")
            lines.append("  fi")
            lines.append("  if [[ \"$INSTALL_SUCCEEDED\" -eq 1 || \"$ROLLBACK_DONE\" -eq 1 ]]; then")
            lines.append("    exit \"$exit_rc\"")
            lines.append("  fi")
            lines.append("  ROLLBACK_DONE=1")
            lines.append("  if [[ \"$MUTATED_DISK\" -eq 1 && -n \"$PHYSICAL_DISK\" && -n \"$APFS_STORE\" ]]; then")
            lines.append("    echo \"@@ROLLBACK_START@@\"")
            lines.append("    echo \"[ROLLBACK] Автоматический откат (rc=$exit_rc): удаление временных разделов на $PHYSICAL_DISK и возврат места в $APFS_STORE...\"")
            lines.append("    set +e")
            lines.append("    ALL_SLICES=\"$(/usr/sbin/diskutil list \"$PHYSICAL_DISK\" | /usr/bin/awk '/disk[0-9]+s[0-9]+$/ {print $NF}')\"")
            lines.append("    while IFS= read -r slice; do")
            lines.append("      [[ -z \"$slice\" || \"$slice\" == \"$APFS_STORE\" ]] && continue")
            lines.append("      case \"$slice\" in")
            lines.append("        disk0s1|disk0s2|disk0s3) continue ;;")
            lines.append("      esac")
            lines.append("      IS_NEW=0")
            lines.append("      case \"$PRE_EXISTING_SLICES\" in")
            lines.append("        *\" $slice \"*) IS_NEW=0 ;;")
            lines.append("        *) IS_NEW=1 ;;")
            lines.append("      esac")
            lines.append("      INFO_TXT=\"$(/usr/sbin/diskutil info \"$slice\" 2>/dev/null || true)\"")
            lines.append("      PART_TYPE=\"$(printf '%s\\n' \"$INFO_TXT\" | /usr/bin/awk -F':' '/Partition Type:/ {sub(/^[ \\t]+/, \"\", $2); print tolower($2); exit}')\"")
            lines.append("      VOL_NAME=\"$(printf '%s\\n' \"$INFO_TXT\" | /usr/bin/awk -F':' '/Volume Name:/ {sub(/^[ \\t]+/, \"\", $2); print toupper($2); exit}')\"")
            lines.append("      # Never touch Recovery / Apple_Boot / HFS, pre-existing APFS/EFI, or pre-existing ASIWIN_EL2_VAULT!")
            lines.append("      case \"$PART_TYPE\" in")
            lines.append("        *recovery*|*apple_boot*|*apple_hfs*) continue ;;")
            lines.append("        *\(PartitionPlan.el2VaultGptTypeGuid.lowercased())*)")
            lines.append("          if [[ \"$IS_NEW\" -ne 1 ]]; then continue; fi")
            lines.append("          ;;")
            lines.append("      esac")
            lines.append("      if [[ \"$VOL_NAME\" == \"\(PartitionPlan.el2VaultVolumeName)\" && \"$IS_NEW\" -ne 1 ]]; then")
            lines.append("        continue")
            lines.append("      fi")
            lines.append("      if [[ \"$PART_TYPE\" == *apfs* ]]; then")
            lines.append("        if [[ \"$IS_NEW\" -eq 1 ]]; then")
            lines.append("          echo \"[ROLLBACK] Удаление нового APFS Stub OS контейнера на $slice...\"")
            lines.append("          /usr/sbin/diskutil apfs deleteContainer \"$slice\" >/dev/null 2>&1 || true")
            lines.append("          /usr/sbin/diskutil eraseVolume free none \"$slice\" >/dev/null 2>&1 || true")
            lines.append("        fi")
            lines.append("        continue")
            lines.append("      fi")
            lines.append("      if [[ \"$PART_TYPE\" == \"efi\" && \"$IS_NEW\" -ne 1 ]]; then")
            lines.append("        continue")
            lines.append("      fi")
            lines.append("      if [[ \"$VOL_NAME\" == \"ASIWIN_TMP\" || \"$VOL_NAME\" == \"WINESP\" || \"$VOL_NAME\" == \"WIN11\" || \"$IS_NEW\" -eq 1 ]]; then")
            lines.append("        echo \"[ROLLBACK] Удаление раздела $slice ($VOL_NAME)...\"")
            lines.append("        /usr/sbin/diskutil unmount force \"$slice\" >/dev/null 2>&1 || true")
            lines.append("        if ! /usr/sbin/diskutil eraseVolume free none \"$slice\"; then")
            lines.append("          sleep 1")
            lines.append("          /usr/sbin/diskutil unmount force \"$slice\" >/dev/null 2>&1 || true")
            lines.append("          /usr/sbin/diskutil eraseVolume free none \"$slice\" || true")
            lines.append("        fi")
            lines.append("      fi")
            lines.append("    done <<< \"$ALL_SLICES\"")
            lines.append("    echo \"[ROLLBACK] Расширение APFS контейнера $APFS_STORE обратно до 100%...\"")
            lines.append("    asiwin_expand_apfs_if_possible \"$APFS_STORE\" || true")
            lines.append("    if [[ -f \"$LAUNCH_DAEMON_PLIST\" ]]; then")
            lines.append("      /bin/launchctl bootout system \"$LAUNCH_DAEMON_PLIST\" >/dev/null 2>&1 || true")
            lines.append("      /bin/rm -f \"$LAUNCH_DAEMON_PLIST\" || true")
            lines.append("    fi")
            lines.append("    if [[ -f \"$PRIV_RECLAIM_SCRIPT\" ]]; then")
            lines.append("      /bin/rm -f \"$PRIV_RECLAIM_SCRIPT\" || true")
            lines.append("    fi")
            lines.append("    if [[ -n \"$LAUNCH_AGENT_PLIST\" && -f \"$LAUNCH_AGENT_PLIST\" ]]; then")
            lines.append("      /bin/launchctl bootout \"gui/$TARGET_UID\" \"$LAUNCH_AGENT_PLIST\" >/dev/null 2>&1 || true")
            lines.append("      /bin/rm -f \"$LAUNCH_AGENT_PLIST\" || true")
            lines.append("    fi")
            lines.append("    if [[ -n \"$RECLAIM_SCRIPT\" && -f \"$RECLAIM_SCRIPT\" ]]; then")
            lines.append("      /bin/rm -f \"$RECLAIM_SCRIPT\" || true")
            lines.append("    fi")
            lines.append("    echo \"@@ROLLBACK_DONE@@\"")
            lines.append("  fi")
            lines.append("  if [[ -n \"$CANCEL_FILE\" && -f \"$CANCEL_FILE\" ]]; then")
            lines.append("    exit 130")
            lines.append("  fi")
            lines.append("  exit \"$exit_rc\"")
            lines.append("}")
            lines.append("trap asiwin_rollback_on_abort EXIT INT TERM HUP")
            lines.append("")
            lines.append("run_asiwin_cmd() {")
            lines.append("  local killable=\"$1\"")
            lines.append("  shift")
            lines.append("  if [[ -n \"$CANCEL_FILE\" && -f \"$CANCEL_FILE\" ]]; then")
            lines.append("    echo \"[CANCEL] Получен запрос отмены — запускаем автоматический откат...\"")
            lines.append("    return 130")
            lines.append("  fi")
            lines.append("  \"$@\" &")
            lines.append("  local pid=$!")
            lines.append("  local cancelled=0")
            lines.append("  while kill -0 \"$pid\" 2>/dev/null; do")
            lines.append("    if [[ -n \"$CANCEL_FILE\" && -f \"$CANCEL_FILE\" && \"$cancelled\" -eq 0 ]]; then")
            lines.append("      cancelled=1")
            lines.append("      if [[ \"$killable\" -eq 1 ]]; then")
            lines.append("        echo \"[CANCEL] Остановка текущей операции (pid=$pid) и автоматический откат...\"")
            lines.append("        kill -TERM \"$pid\" 2>/dev/null || true")
            lines.append("        sleep 1")
            lines.append("        kill -KILL \"$pid\" 2>/dev/null || true")
            lines.append("      else")
            lines.append("        echo \"[CANCEL] Ожидание безопасного завершения атомарной операции diskutil перед откатом...\"")
            lines.append("      fi")
            lines.append("    fi")
            lines.append("    sleep 0.25")
            lines.append("  done")
            lines.append("  local rc=0")
            lines.append("  wait \"$pid\" || rc=$?")
            lines.append("  if [[ \"$cancelled\" -eq 1 || ( -n \"$CANCEL_FILE\" && -f \"$CANCEL_FILE\" ) ]]; then")
            lines.append("    return 130")
            lines.append("  fi")
            lines.append("  return \"$rc\"")
            lines.append("}")
        }
        lines.append("")

        for stage in PipelineStage.allCases {
            let cmds = plannedCommands.filter { $0.stage == stage }
            guard !cmds.isEmpty else { continue }
            lines.append("echo \"@@STAGE:\(stage.rawValue)@@\"")
            if enableAutoRollback && stage == .partition {
                lines.append("MUTATED_DISK=1")
            }
            for cmd in cmds {
                let isAddPartition = (cmd.executable == "/usr/sbin/diskutil" && cmd.arguments.first == "addPartition")
                let isTmpAdd = isAddPartition && cmd.arguments.contains(stagingVolumeName)
                let isWinEspRawEfiAdd = isAddPartition && cmd.arguments.contains("%\(PartitionPlan.winEspGptTypeGuid)%")
                let isVaultAdd = isAddPartition && cmd.arguments.contains("%\(PartitionPlan.el2VaultGptTypeGuid)%")
                let isWin11Add = isAddPartition && cmd.arguments.contains("WIN11")
                let isStubAdd = isAddPartition && cmd.arguments.contains(PartitionPlan.stubOsVolumeName)
                let isIsoDetach = (cmd.executable == "/usr/bin/hdiutil" && cmd.arguments.first == "detach" && cmd.arguments.contains("/Volumes/ASIWIN_ISO"))

                // Right BEFORE detaching /Volumes/ASIWIN_ISO, execute case-insensitive WinPE/BCD/boot.sdi/install.{wim,esd} staging!
                if isIsoDetach {
                    if enableAutoRollback {
                        lines.append("run_asiwin_cmd 1 asiwin_stage_iso_winpe_files")
                    } else {
                        lines.append("asiwin_stage_iso_winpe_files")
                    }
                }

                if isAddPartition {
                    lines.append("PREV_SLICES_STEP=\" $(/usr/sbin/diskutil list \(shQuote(targetDisk)) | /usr/bin/awk '/disk[0-9]+s[0-9]+$/ {print $NF}' | /usr/bin/tr '\\n' ' ') \"")
                }

                lines.append("echo \"[CMD] \(cmd.description.replacingOccurrences(of: "\"", with: "'"))\"")
                if cmd.executable == "/bin/launchctl",
                   cmd.arguments.count == 3,
                   cmd.arguments[0] == "bootstrap" {
                    let domain = cmd.arguments[1]
                    let plist = cmd.arguments[2].replacingOccurrences(of: "'", with: "'\\''")
                    lines.append("/bin/launchctl bootout '\(domain)' '\(plist)' >/dev/null 2>&1 || true")
                }

                let renderedShellCmd = renderCommandForShell(cmd)
                if enableAutoRollback {
                    let exeBase = URL(fileURLWithPath: cmd.executable).lastPathComponent.lowercased()
                    if cmd.executable == "/usr/sbin/diskutil",
                       cmd.arguments.count == 4,
                       cmd.arguments[0] == "apfs",
                       cmd.arguments[1] == "resizeContainer",
                       cmd.arguments[3] == "0" {
                        lines.append("run_asiwin_cmd 0 asiwin_expand_apfs_if_possible \(shQuote(cmd.arguments[2]))")
                    } else {
                        let killable = (exeBase == "diskutil") ? "0" : "1"
                        lines.append("run_asiwin_cmd \(killable) \(renderedShellCmd)")
                    }
                } else {
                    lines.append(renderedShellCmd)
                }

                if isTmpAdd {
                    lines.append("ASIWIN_TMP_DEV=\"$(asiwin_resolve_new_slice \(shQuote(targetDisk)) \"$PREV_SLICES_STEP\")\"")
                    lines.append("asiwin_wait_mount \"$ASIWIN_TMP_DEV\" \"/Volumes/\(stagingVolumeName)\" 80")
                } else if isWinEspRawEfiAdd {
                    lines.append("ASIWIN_WINESP_DEV=\"$(asiwin_resolve_new_slice \(shQuote(targetDisk)) \"$PREV_SLICES_STEP\")\"")
                    if enableAutoRollback {
                        lines.append("run_asiwin_cmd 0 asiwin_format_and_mount_winesp \"$ASIWIN_WINESP_DEV\"")
                    } else {
                        lines.append("asiwin_format_and_mount_winesp \"$ASIWIN_WINESP_DEV\"")
                    }
                } else if isVaultAdd {
                    lines.append("ASIWIN_VAULT_DEV=\"$(asiwin_resolve_new_slice \(shQuote(targetDisk)) \"$PREV_SLICES_STEP\")\"")
                    if enableAutoRollback {
                        lines.append("run_asiwin_cmd 0 asiwin_init_el2_vault \"$ASIWIN_VAULT_DEV\" \"$STAGE_META_DIR/\(BootConfigGenerator.vaultInitImageFileName)\"")
                    } else {
                        lines.append("asiwin_init_el2_vault \"$ASIWIN_VAULT_DEV\" \"$STAGE_META_DIR/\(BootConfigGenerator.vaultInitImageFileName)\"")
                    }
                } else if isWin11Add {
                    lines.append("ASIWIN_WIN11_DEV=\"$(asiwin_resolve_new_slice \(shQuote(targetDisk)) \"$PREV_SLICES_STEP\")\"")
                    lines.append("asiwin_wait_mount \"$ASIWIN_WIN11_DEV\" \"/Volumes/WIN11\" 80")
                } else if isStubAdd {
                    lines.append("ASIWIN_STUB_DEV=\"$(asiwin_resolve_new_slice \(shQuote(targetDisk)) \"$PREV_SLICES_STEP\")\"")
                    lines.append("asiwin_wait_mount \"$ASIWIN_STUB_DEV\" \"/Volumes/\(PartitionPlan.stubOsVolumeName)\" 80")
                }
            }
            // Right after Stage 2 creates ASIWIN_TMP / WINESP / ASIWIN_EL2_VAULT / WIN11 / AsiWin,
            // fail-closed capture and patch real GPT UUIDs into ALL manifests, boot.cfg, HealthSvc & reclaim scripts!
            if stage == .partition {
                lines.append("asiwin_capture_and_patch_gpt_guids \"$STAGE_META_DIR\"")
            }
            // Right after Stage 5 stages AsiWin files, bind Preboot/Recovery roles inside the AsiWin APFS Stub container (macOS <= 15)!
            if stage == .stageBootStub, !hollowStubBlocked, let store = apfsPhysicalStore, let src = bootBinSourcePath, !src.isEmpty {
                lines.append("asiwin_provision_apfs_stub '/Volumes/AsiWin' \"$STAGE_META_DIR/stub\" \"$BOOT_BIN_SRC\" \"$BOOT_BIN_NAME\" \(shQuote(store))")
            }
            lines.append("")
        }
        if enableAutoRollback {
            lines.append("INSTALL_SUCCEEDED=1")
        }
        lines.append("echo \"@@DONE@@\"")
        return lines.joined(separator: "\n") + "\n"
    }

    // MARK: - Safe ASIWIN_TMP Post-Install Reclaim Execution

    public func executeReclaim(
        staging: StagingPartitionInfo,
        plannedCommands: [PlannedCommand],
        dryRun: Bool
    ) async -> PipelineResult {
        logger.info(
            .partition,
            "Запуск возврата места временного раздела \(staging.volumeName) (\(staging.deviceIdentifier)) -> APFS \(staging.apfsPhysicalStore) [\(dryRun ? "DRY-RUN" : "LIVE")]"
        )

        guard !plannedCommands.isEmpty else {
            let err = "Пустой план команд возврата \(staging.volumeName)."
            logger.error(.partition, err)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
        }

        for cmd in plannedCommands {
            guard SafetyPolicy.validateReclaimCommandSafety(cmd, staging: staging) else {
                let err = "SafetyPolicy заблокировала небезопасную команду очистки \(staging.volumeName): \(cmd.renderedCommandLine)"
                logger.error(.partition, err, exitCode: 126)
                return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
            }
        }
        logger.assertLog(.verify, "SafetyPolicy: все \(plannedCommands.count) команд очистки \(staging.volumeName) прошли проверку безопасности.")

        if dryRun {
            for cmd in plannedCommands {
                logger.cmd(.partition, "[DRY-RUN] \(cmd.description)", command: cmd.renderedCommandLine)
                logger.stdout(.partition, "[DRY-RUN] OK (симуляция очистки, 0 записей на диск)")
            }
            logger.assertLog(.verify, "Dry-Run очистки \(staging.volumeName) завершён: 0 изменений диска.")
            return PipelineResult(succeeded: true, cancelled: false)
        }

        let scriptURL = URL(fileURLWithPath: "/tmp/asiwin-reclaim-\(UUID().uuidString).sh")
        var lines: [String] = [
            "#!/bin/bash",
            "set -euo pipefail",
            "exec </dev/null",
            "# AsiWin Safe Reclaim Script for \(staging.volumeName) (\(staging.deviceIdentifier)) -> \(staging.apfsPhysicalStore)"
        ]
        for cmd in plannedCommands {
            lines.append("echo \"[RECLAIM] \(cmd.description.replacingOccurrences(of: "\"", with: "'"))\"")
            if cmd.executable == "/bin/launchctl", cmd.arguments.first == "bootout" {
                lines.append("\(cmd.renderedCommandLine) || true")
            } else {
                lines.append(cmd.renderedCommandLine)
            }
        }
        let scriptContent = lines.joined(separator: "\n") + "\n"

        do {
            try scriptContent.write(to: scriptURL, atomically: true, encoding: .utf8)
            try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: scriptURL.path)
        } catch {
            let err = "Не удалось создать скрипт очистки \(staging.volumeName): \(error.localizedDescription)"
            logger.error(.partition, err)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
        }
        defer { try? FileManager.default.removeItem(at: scriptURL) }

        let promptText = "AsiWin Installer требуются права администратора macOS для удаления временного раздела ASIWIN_TMP и возврата места в macOS."
        let appleScript = "do shell script \"'\(scriptURL.path)'\" with prompt \"\(promptText)\" with administrator privileges"
        let output = await Task.detached(priority: .userInitiated) {
            HardwareInspector.runReadOnlyCommand("/usr/bin/osascript", arguments: ["-e", appleScript], timeoutSeconds: 180.0)
        }.value

        if !output.stdout.isEmpty {
            for line in output.stdout.split(separator: "\n") {
                logger.stdout(.partition, String(line))
            }
        }
        if !output.stderr.isEmpty {
            for line in output.stderr.split(separator: "\n") {
                logger.stderr(.partition, String(line))
            }
        }

        if output.exitCode == 0 {
            logger.assertLog(.verify, "Временный раздел \(staging.volumeName) удалён, место возвращено в macOS (\(staging.apfsPhysicalStore)).")
            return PipelineResult(succeeded: true, cancelled: false)
        } else {
            let err = output.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
            let msg = err.isEmpty ? "Очистка \(staging.volumeName) завершилась с кодом \(output.exitCode)." : err
            logger.error(.partition, msg, exitCode: output.exitCode)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: msg)
        }
    }

    // MARK: - Safe Cleanup of Leftover Partitions & Free Space from Previous Aborted Install

    public func executeLeftoverCleanup(
        residue: PreviousInstallResidue,
        plannedCommands: [PlannedCommand],
        dryRun: Bool
    ) async -> PipelineResult {
        logger.info(
            .partition,
            "Запуск очистки остатков прошлой установки (\(residue.summaryDescription)) -> APFS \(residue.apfsPhysicalStore) [\(dryRun ? "DRY-RUN" : "LIVE")]"
        )

        guard !plannedCommands.isEmpty else {
            let err = "Пустой план очистки остатков прошлой установки."
            logger.error(.partition, err)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
        }

        for cmd in plannedCommands {
            guard SafetyPolicy.validateLeftoverCleanupCommandSafety(cmd, residue: residue) else {
                let err = "SafetyPolicy заблокировала небезопасную команду очистки остатков: \(cmd.renderedCommandLine)"
                logger.error(.partition, err, exitCode: 126)
                return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
            }
        }
        logger.assertLog(.verify, "SafetyPolicy: все \(plannedCommands.count) команд очистки остатков прошли проверку безопасности.")

        if dryRun {
            for cmd in plannedCommands {
                logger.cmd(.partition, "[DRY-RUN] \(cmd.description)", command: cmd.renderedCommandLine)
                logger.stdout(.partition, "[DRY-RUN] OK (симуляция очистки, 0 записей на диск)")
            }
            return PipelineResult(succeeded: true, cancelled: false)
        }

        let scriptURL = URL(fileURLWithPath: "/tmp/asiwin-cleanup-\(UUID().uuidString).sh")
        var lines: [String] = [
            "#!/bin/bash",
            "set -euo pipefail",
            "exec </dev/null",
            "# AsiWin Safe Cleanup of Leftover Previous Install Partitions -> \(residue.apfsPhysicalStore)",
            "asiwin_expand_apfs_if_possible() {",
            "  local store=\"$1\"",
            "  local lim_out cur_b max_b",
            "  lim_out=\"$(/usr/sbin/diskutil apfs resizeContainer \"$store\" limits 2>/dev/null || true)\"",
            "  cur_b=\"$(printf '%s\\n' \"$lim_out\" | /usr/bin/awk '/Current Container size:/ {for(i=1;i<=NF;i++) if($i~/^\\([0-9]+$/){gsub(/\\(/,\"\",$i); print $i; exit}}')\"",
            "  max_b=\"$(printf '%s\\n' \"$lim_out\" | /usr/bin/awk '/Maximum \\(constrained/ {for(i=1;i<=NF;i++) if($i~/^\\([0-9]+$/){gsub(/\\(/,\"\",$i); print $i; exit}}')\"",
            "  if [[ -n \"$cur_b\" && -n \"$max_b\" && \"$max_b\" -gt $((cur_b + 16777216)) ]]; then",
            "    /usr/sbin/diskutil apfs resizeContainer \"$store\" 0",
            "  else",
            "    echo \"[CLEANUP] Контейнер $store уже занимает всё доступное смежное пространство.\"",
            "  fi",
            "}"
        ]
        for cmd in plannedCommands {
            lines.append("echo \"[CLEANUP] \(cmd.description.replacingOccurrences(of: "\"", with: "'"))\"")
            if cmd.executable == "/usr/sbin/diskutil", cmd.arguments.first == "eraseVolume", let slice = cmd.arguments.last {
                lines.append("/usr/sbin/diskutil unmount force '\(slice)' >/dev/null 2>&1 || true")
                lines.append(cmd.renderedCommandLine)
            } else if cmd.executable == "/usr/sbin/diskutil",
                      cmd.arguments.count == 4,
                      cmd.arguments[0] == "apfs",
                      cmd.arguments[1] == "resizeContainer",
                      cmd.arguments[3] == "0" {
                lines.append("asiwin_expand_apfs_if_possible '\(cmd.arguments[2])'")
            } else if cmd.executable == "/bin/launchctl", cmd.arguments.first == "bootout" {
                lines.append("\(cmd.renderedCommandLine) || true")
            } else {
                lines.append(cmd.renderedCommandLine)
            }
        }
        let scriptContent = lines.joined(separator: "\n") + "\n"

        do {
            try scriptContent.write(to: scriptURL, atomically: true, encoding: .utf8)
            try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: scriptURL.path)
        } catch {
            let err = "Не удалось создать скрипт очистки остатков: \(error.localizedDescription)"
            logger.error(.partition, err)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: err)
        }
        defer { try? FileManager.default.removeItem(at: scriptURL) }

        let promptText = "AsiWin Installer требуются права администратора macOS для удаления остаточных разделов прошлой установки и возврата места в macOS."
        let appleScript = "do shell script \"'\(scriptURL.path)'\" with prompt \"\(promptText)\" with administrator privileges"
        let output = await Task.detached(priority: .userInitiated) {
            HardwareInspector.runReadOnlyCommand("/usr/bin/osascript", arguments: ["-e", appleScript], timeoutSeconds: 180.0)
        }.value

        if !output.stdout.isEmpty {
            for line in output.stdout.split(separator: "\n") {
                logger.stdout(.partition, String(line))
            }
        }
        if !output.stderr.isEmpty {
            for line in output.stderr.split(separator: "\n") {
                logger.stderr(.partition, String(line))
            }
        }

        if output.exitCode == 0 {
            logger.assertLog(.verify, "Остатки прошлой установки удалены, место полностью возвращено в macOS (\(residue.apfsPhysicalStore)).")
            return PipelineResult(succeeded: true, cancelled: false)
        } else if output.stderr.contains("(-128)") || output.stderr.localizedCaseInsensitiveContains("User canceled") {
            let msg = "Очистка отменена пользователем."
            logger.warn(.partition, msg)
            return PipelineResult(succeeded: false, cancelled: true, errorMessage: msg)
        } else {
            let err = output.stderr.trimmingCharacters(in: .whitespacesAndNewlines)
            let msg = err.isEmpty ? "Очистка остатков завершилась с кодом \(output.exitCode)." : err
            logger.error(.partition, msg, exitCode: output.exitCode)
            return PipelineResult(succeeded: false, cancelled: false, errorMessage: msg)
        }
    }
}
