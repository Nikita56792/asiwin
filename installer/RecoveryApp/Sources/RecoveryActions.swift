// RecoveryActions.swift - Strict fail-closed 1TR safety gates, bputil/kmutil enrollment, and volume finalization.
// SPDX-License-Identifier: MIT

import Darwin
import Foundation

struct EnrollmentContext {
    let volumeURL: URL
    let configURL: URL
    let config: InstallConfig
    let previewMode: Bool
    let detectedAdminShortName: String?
}

struct ConfigCheckReport {
    let volumeURL: URL
    let configURL: URL
    let config: InstallConfig
    let stage1URL: URL
    let stage1Exists: Bool
    let stage1Sha256Actual: String?
    let stage1Sha256Matches: Bool?
    let expandedURL: URL?
    let expandedExists: Bool
    let expandedSha256Actual: String?
    let expandedSha256Matches: Bool?
    let detectedAdminShortName: String?
}

enum RecoveryActions {
    static let recoverySentinelPath = "/System/Installation/CDIS"
    static let diskutilPath = "/usr/sbin/diskutil"
    static let bputilPath = "/usr/bin/bputil"
    static let kmutilPath = "/usr/bin/kmutil"
    static let mountPath = "/sbin/mount"
    static let blessPath = "/usr/sbin/bless"
    static let rebootPath = "/sbin/reboot"
    static let terminalExecutablePath = "/System/Applications/Utilities/Terminal.app/Contents/MacOS/Terminal"
    static let configRelativePath = "AsiWinRecovery/install-config.json"

    // MARK: - Runtime Discovery (Zero Hardcoded /Volumes/... Paths)

    static func resolveVolumeURL(overridePath: String?) -> URL {
        if let overridePath, !overridePath.isEmpty {
            return URL(fileURLWithPath: overridePath).resolvingSymlinksInPath().standardizedFileURL
        }
        return Bundle.main.bundleURL
            .deletingLastPathComponent()
            .resolvingSymlinksInPath()
            .standardizedFileURL
    }

    static func configURL(under volumeURL: URL) -> URL {
        volumeURL.appendingPathComponent(configRelativePath)
    }

    static func loadContext(options: LaunchOptions) throws -> EnrollmentContext {
        let volumeURL = resolveVolumeURL(overridePath: options.volumeOverridePath)

        if options.previewMode {
            let cfgURL: URL
            let cfg: InstallConfig
            if let explicit = options.checkConfigPath, !explicit.isEmpty {
                cfgURL = URL(fileURLWithPath: explicit)
                cfg = try InstallConfig.load(from: cfgURL)
            } else {
                let candidate = configURL(under: volumeURL)
                if FileManager.default.fileExists(atPath: candidate.path) {
                    cfgURL = candidate
                    cfg = try InstallConfig.load(from: candidate)
                } else {
                    cfgURL = candidate
                    cfg = InstallConfig.previewSample()
                }
            }
            let admin = cfg.trimmedOwnerShortName ?? "admin"
            return EnrollmentContext(
                volumeURL: volumeURL,
                configURL: cfgURL,
                config: cfg,
                previewMode: true,
                detectedAdminShortName: admin
            )
        }

        let cfgURL = configURL(under: volumeURL)
        let config = try InstallConfig.load(from: cfgURL)
        let admin = discoverAdminShortName(config: config)
        return EnrollmentContext(
            volumeURL: volumeURL,
            configURL: cfgURL,
            config: config,
            previewMode: false,
            detectedAdminShortName: admin
        )
    }

    /// Pre-fill macOS admin short name from `install-config.json` or mounted Preboot `AdminUserRecoveryInfo.plist`.
    static func discoverAdminShortName(config: InstallConfig) -> String? {
        if let configured = config.trimmedOwnerShortName {
            return configured
        }

        let groupUUID = config.normalizedGroupUUID
        let fm = FileManager.default
        var candidatePlists: [URL] = []

        // 1. Standard system Preboot mount (macOS / paired 1TR)
        let sysPreboot = URL(fileURLWithPath: "/System/Volumes/Preboot")
        if !groupUUID.isEmpty {
            candidatePlists.append(
                sysPreboot
                    .appendingPathComponent(groupUUID)
                    .appendingPathComponent("var/db/AdminUserRecoveryInfo.plist")
            )
        }

        // 2. Dynamically inspect all mounted volumes (zero hardcoded /Volumes/... paths!)
        let mounted = fm.mountedVolumeURLs(includingResourceValuesForKeys: [.volumeNameKey], options: []) ?? []
        for mountURL in mounted {
            if !groupUUID.isEmpty {
                candidatePlists.append(
                    mountURL
                        .appendingPathComponent(groupUUID)
                        .appendingPathComponent("var/db/AdminUserRecoveryInfo.plist")
                )
            }
        }

        // 3. Fallback: any UUID directory on mounted Preboot volumes
        for mountURL in [sysPreboot] + mounted {
            let volName = (try? mountURL.resourceValues(forKeys: [.volumeNameKey]).volumeName) ?? mountURL.lastPathComponent
            if volName.lowercased() == "preboot" || mountURL.path == "/System/Volumes/Preboot" {
                if let children = try? fm.contentsOfDirectory(at: mountURL, includingPropertiesForKeys: nil, options: [.skipsHiddenFiles]) {
                    for child in children where InstallConfig.isValidUUID(child.lastPathComponent) {
                        candidatePlists.append(child.appendingPathComponent("var/db/AdminUserRecoveryInfo.plist"))
                    }
                }
            }
        }

        var seenPaths = Set<String>()
        for plistURL in candidatePlists {
            let path = plistURL.standardizedFileURL.path
            guard seenPaths.insert(path).inserted else { continue }
            if let shortName = parseFirstAdminShortName(fromAdminRecoveryPlist: plistURL) {
                return shortName
            }
        }

        return nil
    }

    static func parseFirstAdminShortName(fromAdminRecoveryPlist url: URL) -> String? {
        guard let data = try? Data(contentsOf: url),
              let obj = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
              let dict = obj as? [String: Any] else {
            return nil
        }

        // Top-level dictionary maps admin shortName -> user info dictionary (AuthenticationAuthority / GeneratedUID / RealName).
        let candidates = dict.compactMap { (key, value) -> String? in
            guard let info = value as? [String: Any] else { return nil }
            let looksLikeUser = info["GeneratedUID"] != nil || info["AuthenticationAuthority"] != nil || info["RealName"] != nil
            guard looksLikeUser else { return nil }
            let trimmed = key.trimmingCharacters(in: .whitespacesAndNewlines)
            return trimmed.isEmpty ? nil : trimmed
        }.sorted()

        return candidates.first
    }

    // MARK: - CLI Config Validator (--check-config)

    static func checkConfig(configPath: String?, volumeOverridePath: String?) throws -> ConfigCheckReport {
        let cfgURL: URL
        let volumeURL: URL

        if let configPath, !configPath.isEmpty {
            cfgURL = URL(fileURLWithPath: configPath).resolvingSymlinksInPath().standardizedFileURL
            if let volumeOverridePath, !volumeOverridePath.isEmpty {
                volumeURL = URL(fileURLWithPath: volumeOverridePath).resolvingSymlinksInPath().standardizedFileURL
            } else {
                // Infer volume root when config is `<volume>/AsiWinRecovery/install-config.json`
                let parent = cfgURL.deletingLastPathComponent()
                if parent.lastPathComponent == "AsiWinRecovery" {
                    volumeURL = parent.deletingLastPathComponent()
                } else {
                    volumeURL = parent
                }
            }
        } else {
            volumeURL = resolveVolumeURL(overridePath: volumeOverridePath)
            cfgURL = configURL(under: volumeURL)
        }

        let config = try InstallConfig.load(from: cfgURL)
        let stage1URL = try SafePathResolver.resolve(relativePath: config.trimmedStage1RelPath, under: volumeURL)
        let fm = FileManager.default
        let stage1Exists = fm.fileExists(atPath: stage1URL.path)
        var stage1Actual: String?
        var stage1Matches: Bool?
        if stage1Exists {
            let digest = try CryptoUtils.sha256Hex(ofFileAt: stage1URL)
            stage1Actual = digest
            stage1Matches = (digest == config.normalizedStage1Sha256)
        }

        var expURL: URL?
        var expExists = false
        var expActual: String?
        var expMatches: Bool?
        if let expRel = config.trimmedStage1ExpandedRelPath {
            let resolved = try SafePathResolver.resolve(relativePath: expRel, under: volumeURL)
            expURL = resolved
            expExists = fm.fileExists(atPath: resolved.path)
            if expExists {
                let digest = try CryptoUtils.sha256Hex(ofFileAt: resolved)
                expActual = digest
                if let expectedExp = config.normalizedStage1ExpandedSha256 {
                    expMatches = (digest == expectedExp)
                }
            }
        }

        return ConfigCheckReport(
            volumeURL: volumeURL,
            configURL: cfgURL,
            config: config,
            stage1URL: stage1URL,
            stage1Exists: stage1Exists,
            stage1Sha256Actual: stage1Actual,
            stage1Sha256Matches: stage1Matches,
            expandedURL: expURL,
            expandedExists: expExists,
            expandedSha256Actual: expActual,
            expandedSha256Matches: expMatches,
            detectedAdminShortName: discoverAdminShortName(config: config)
        )
    }

    // MARK: - Full Fail-Closed Enrollment Flow (Gates 1-5 + Steps A, B, C)

    static func runEnrollment(
        context: EnrollmentContext,
        username rawUsername: String,
        password: String,
        onProgress: @escaping (EnrollmentPhase, Double, String) -> Void,
        onLog: @escaping (String) -> Void
    ) throws {
        let username = rawUsername.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !username.isEmpty else {
            throw RecoveryError.invalidCredentials(
                detail: "Введите короткое имя администратора macOS (short name)."
            )
        }
        guard !password.isEmpty else {
            throw RecoveryError.invalidCredentials(
                detail: "Введите пароль администратора macOS."
            )
        }

        if context.previewMode {
            runPreviewSimulation(
                context: context,
                username: username,
                onProgress: onProgress,
                onLog: onLog
            )
            return
        }

        let config = context.config
        let volumeURL = context.volumeURL
        let volumePath = volumeURL.path

        // ------------------------------------------------------------------
        // GATE 1: RecoveryOS Sentinel + Root UID
        // ------------------------------------------------------------------
        onProgress(.preflight, 5, "Gate 1: Проверка среды 1TR RecoveryOS и прав root...")
        onLog("=== AsiWin Recovery Enrollment Start ===")
        onLog("Target volume : \(volumePath)")
        onLog("Config path   : \(context.configURL.path)")
        onLog("Volume name   : \(config.volumeName)")
        onLog("System UUID   : \(config.normalizedSystemUUID)")
        onLog("Group UUID    : \(config.normalizedGroupUUID)")
        onLog("Boot mode     : \(config.bootMode.displayName)")

        guard FileManager.default.fileExists(atPath: recoverySentinelPath) else {
            throw RecoveryError.notInRecoveryOS(
                detail: "Отсутствует \(recoverySentinelPath) — приложение запущено не в RecoveryOS."
            )
        }
        guard geteuid() == 0 else {
            throw RecoveryError.notInRecoveryOS(
                detail: "Требуются права root (euid=\(geteuid()), ожидалось 0)."
            )
        }
        onLog("[OK] Gate 1 passed: RecoveryOS sentinel present & euid == 0.")

        // ------------------------------------------------------------------
        // GATE 2: diskutil info -plist VolumeUUID / GroupUUID / Protected macOS Guard
        // ------------------------------------------------------------------
        onProgress(.preflight, 12, "Gate 2: Проверка UUID тома и защита Macintosh HD...")
        guard volumePath != "/" else {
            throw RecoveryError.protectedMacOSRefusal(detail: "Целевой том не может быть корневым '/'.")
        }

        let diskInfo = try inspectDiskutilVolume(volumePath: volumePath, onLog: onLog)
        let actualSysUUID = diskInfo.volumeUUID.uppercased()
        let actualGroupUUID = diskInfo.groupUUID.uppercased()
        let actualVolName = diskInfo.volumeName

        onLog("[INFO] diskutil VolumeName       = \(actualVolName)")
        onLog("[INFO] diskutil VolumeUUID       = \(actualSysUUID)")
        onLog("[INFO] diskutil APFSVolumeGroupID= \(actualGroupUUID)")

        if InstallConfig.protectedVolumeNamesLower.contains(actualVolName.lowercased()) {
            throw RecoveryError.protectedMacOSRefusal(
                detail: "Целевой том '\(actualVolName)' является защищённым системным томом macOS."
            )
        }
        if !config.normalizedProtectedMacOSGroupUUID.isEmpty {
            if actualGroupUUID == config.normalizedProtectedMacOSGroupUUID
                || config.normalizedGroupUUID == config.normalizedProtectedMacOSGroupUUID {
                throw RecoveryError.protectedMacOSRefusal(
                    detail: "APFSVolumeGroupID \(actualGroupUUID) совпадает с защищённым томом Macintosh HD (\(config.normalizedProtectedMacOSGroupUUID))!"
                )
            }
        }
        guard actualSysUUID == config.normalizedSystemUUID else {
            throw RecoveryError.volumeVerificationFailed(
                detail: "VolumeUUID \(actualSysUUID) != ожидаемому \(config.normalizedSystemUUID)."
            )
        }
        guard actualGroupUUID == config.normalizedGroupUUID else {
            throw RecoveryError.volumeVerificationFailed(
                detail: "APFSVolumeGroupID \(actualGroupUUID) != ожидаемому \(config.normalizedGroupUUID)."
            )
        }
        onLog("[OK] Gate 2 passed: VolumeUUID & APFSVolumeGroupID verified; protected macOS volume untouched.")

        // ------------------------------------------------------------------
        // GATE 3: Paired 1TR RecoveryOS Verification (bputil -d -v <groupUUID>)
        // ------------------------------------------------------------------
        onProgress(.preflight, 20, "Gate 3: Проверка парного режима One True RecoveryOS (1TR)...")
        let bpInspect = try PTYProcessRunner.runStandard(
            executable: bputilPath,
            arguments: ["-d", "-v", config.normalizedGroupUUID],
            timeoutSeconds: 30
        )
        onLog("[CMD] \(bputilPath) -d -v \(config.normalizedGroupUUID) -> exit \(bpInspect.exitCode)")
        let bpLower = bpInspect.combinedOutput.lowercased()
        let is1TR = bpLower.contains("one true recoveryos")
        let isNotPaired = bpLower.contains("not paired")
        if !bpInspect.succeeded || !is1TR || isNotPaired {
            onLog("[FAIL] bputil policy inspection output:\n\(bpInspect.combinedOutput)")
            throw RecoveryError.notPairedOneTrueRecovery(
                volumeName: config.volumeName,
                rawOutput: bpInspect.combinedOutput
            )
        }
        onLog("[OK] Gate 3 passed: Paired One True RecoveryOS (1TR) confirmed.")

        // ------------------------------------------------------------------
        // GATE 4: Stage 1 Payload SHA-256 Verification (CommonCrypto CC_SHA256)
        // ------------------------------------------------------------------
        onProgress(.preflight, 28, "Gate 4: Проверка SHA-256 загрузчика Stage 1...")
        let stage1URL = try SafePathResolver.resolve(
            relativePath: config.trimmedStage1RelPath,
            under: volumeURL
        )
        let expandedURL: URL?
        if let expRel = config.trimmedStage1ExpandedRelPath {
            expandedURL = try SafePathResolver.resolve(relativePath: expRel, under: volumeURL)
        } else {
            expandedURL = nil
        }

        let usePreExpanded: Bool
        let verifiedPayloadURL: URL
        if config.bootMode == .macho,
           let expURL = expandedURL,
           FileManager.default.fileExists(atPath: expURL.path),
           let expectedExpHash = config.normalizedStage1ExpandedSha256 {
            onLog("[INFO] Verifying pre-expanded Stage 1 SHA-256: \(expURL.path)")
            let actualHash = try CryptoUtils.sha256Hex(ofFileAt: expURL)
            guard actualHash == expectedExpHash else {
                throw RecoveryError.payloadHashMismatch(
                    path: expURL.path,
                    expected: expectedExpHash,
                    actual: actualHash
                )
            }
            onLog("[OK] Gate 4 passed: Pre-expanded payload SHA-256 verified (\(actualHash)).")
            usePreExpanded = true
            verifiedPayloadURL = expURL
        } else {
            guard FileManager.default.fileExists(atPath: stage1URL.path) else {
                throw RecoveryError.payloadMissing(path: stage1URL.path)
            }
            onLog("[INFO] Verifying Stage 1 SHA-256: \(stage1URL.path)")
            let actualHash = try CryptoUtils.sha256Hex(ofFileAt: stage1URL)
            guard actualHash == config.normalizedStage1Sha256 else {
                throw RecoveryError.payloadHashMismatch(
                    path: stage1URL.path,
                    expected: config.normalizedStage1Sha256,
                    actual: actualHash
                )
            }
            onLog("[OK] Gate 4 passed: Stage 1 payload SHA-256 verified (\(actualHash)).")
            usePreExpanded = false
            verifiedPayloadURL = stage1URL
        }

        // ------------------------------------------------------------------
        // GATE 5: Remount Target System Volume Read-Write
        // ------------------------------------------------------------------
        onProgress(.preflight, 35, "Gate 5: Перемонтирование целевого тома на запись (mount -u -w)...")
        let remountRes = try PTYProcessRunner.runStandard(
            executable: mountPath,
            arguments: ["-u", "-w", volumePath],
            timeoutSeconds: 30
        )
        onLog("[CMD] \(mountPath) -u -w \(volumePath) -> exit \(remountRes.exitCode)")
        if !remountRes.succeeded {
            if !FileManager.default.isWritableFile(atPath: volumePath) {
                throw RecoveryError.remountFailed(
                    volumePath: volumePath,
                    detail: remountRes.combinedOutput.trimmingCharacters(in: .whitespacesAndNewlines)
                )
            }
            onLog("[WARN] mount -u -w returned \(remountRes.exitCode), but volume is already writable; continuing.")
        } else {
            onLog("[OK] Gate 5 passed: Target System volume mounted read-write.")
        }

        // ------------------------------------------------------------------
        // STEP A: Permissive Security + Disable Kernel CTRR (bputil -nc)
        // ------------------------------------------------------------------
        onProgress(.securityPolicy, 48, "Шаг A: Настройка Permissive Security и отключение CTRR...")
        try configurePermissivePolicy(
            groupUUID: config.normalizedGroupUUID,
            username: username,
            password: password,
            onLog: onLog
        )

        onProgress(.securityPolicy, 58, "Шаг A: Проверка обновлённой политики LocalPolicy...")
        let bpVerify = try PTYProcessRunner.runStandard(
            executable: bputilPath,
            arguments: ["-d", "-v", config.normalizedGroupUUID],
            timeoutSeconds: 30
        )
        onLog("[CMD] \(bputilPath) -d -v \(config.normalizedGroupUUID) -> exit \(bpVerify.exitCode)")
        guard bpVerify.succeeded, verifyPermissiveAndCTRRDisabled(bpVerify.combinedOutput) else {
            onLog("[FAIL] Post-bputil policy:\n\(bpVerify.combinedOutput)")
            throw RecoveryError.bputilVerificationFailed(
                detail: "После bputil ожидались Permissive Security и Kernel CTRR Status: Disabled."
            )
        }
        onLog("[OK] Step A passed: Permissive Security & Kernel CTRR Status: Disabled confirmed.")

        // ------------------------------------------------------------------
        // STEP B: Enroll Stage 1 via kmutil configure-boot
        // ------------------------------------------------------------------
        switch config.bootMode {
        case .macho:
            let enrollURL: URL
            if usePreExpanded {
                enrollURL = verifiedPayloadURL
                onProgress(.enrollStage1, 66, "Шаг B: Использование предварительно расширенного Mach-O...")
                onLog("[INFO] Using verified pre-expanded Mach-O: \(enrollURL.path)")
            } else {
                let targetExpandURL = expandedURL ?? stage1URL
                onProgress(.enrollStage1, 66, "Шаг B: Sparse-расширение __TEXT_EXEC Mach-O...")
                onLog(
                    "[INFO] Expanding Mach-O sparsely: \(stage1URL.path) -> \(targetExpandURL.path) "
                    + "(slot=\(config.resolvedStage1SlotMiB) MiB, window=\(config.resolvedExecuteWindowMiB) MiB)"
                )
                let report = try MachOExpander.expandSparse(
                    inputURL: stage1URL,
                    outputURL: targetExpandURL,
                    stage1SlotMiB: config.resolvedStage1SlotMiB,
                    executeWindowMiB: config.resolvedExecuteWindowMiB
                )
                onLog(
                    "[OK] Mach-O __TEXT_EXEC: \(report.oldTextExecFileSize) -> \(report.newTextExecSize) B "
                    + "(logical=\(report.outputLogicalBytes) B, physical=\(report.outputPhysicalBytes) B, "
                    + "alreadyExpanded=\(report.wasAlreadyExpanded))"
                )
                enrollURL = targetExpandURL
            }

            onProgress(.enrollStage1, 74, "Шаг B: Проверка Mach-O (kmutil inspect, kcbz == 0)...")
            let inspectRes = try PTYProcessRunner.runStandard(
                executable: kmutilPath,
                arguments: ["inspect", "-z", "-B", enrollURL.path, "--show-mach-boot-properties"],
                timeoutSeconds: 60
            )
            onLog("[CMD] \(kmutilPath) inspect -z -B \(enrollURL.path) --show-mach-boot-properties -> exit \(inspectRes.exitCode)")
            guard inspectRes.succeeded else {
                onLog("[FAIL] kmutil inspect output:\n\(inspectRes.combinedOutput)")
                throw RecoveryError.kmutilInspectFailed(
                    detail: inspectRes.combinedOutput.trimmingCharacters(in: .whitespacesAndNewlines)
                )
            }
            guard let props = MachOBootProperties.parse(fromKmutilOutput: inspectRes.combinedOutput),
                  let kcbz = props.kcbz else {
                onLog("[FAIL] Could not parse boot properties:\n\(inspectRes.combinedOutput)")
                throw RecoveryError.kmutilInspectFailed(
                    detail: "Не удалось распознать Mach-O boot properties (отсутствует kcbz)."
                )
            }
            onLog("[INFO] Mach-O boot properties: kclo=\(props.kclo ?? 0) kcep=\(props.kcep ?? 0) kcrz=\(props.kcrz ?? 0) kcbz=\(kcbz)")
            guard kcbz == 0 else {
                throw RecoveryError.kmutilInspectFailed(
                    detail: "Недопустимое значение kcbz=\(kcbz) (ожидалось 0)."
                )
            }
            onLog("[OK] Verified kcbz == 0.")

            onProgress(.enrollStage1, 82, "Шаг B: Подпись и установка Stage 1 (kmutil configure-boot --compress)...")
            let kmArgs = ["configure-boot", "-c", enrollURL.path, "--compress", "-v", volumePath]
            onLog("[CMD] \(kmutilPath) \(kmArgs.joined(separator: " "))")
            let kmRes = try PTYProcessRunner.runInteractivePTY(
                executable: kmutilPath,
                arguments: kmArgs,
                username: username,
                password: password,
                maxPasswordPrompts: 2,
                timeoutSeconds: 600,
                onLogChunk: { line in onLog("  [kmutil] \(line)") }
            )
            guard kmRes.succeeded else {
                throw RecoveryError.kmutilConfigureBootFailed(
                    detail: "exit \(kmRes.exitCode): \(summarizeFailure(kmRes.combinedOutput))"
                )
            }
            onLog("[OK] Step B passed: Mach-O Stage 1 enrolled via kmutil configure-boot --compress.")

        case .raw:
            onProgress(.enrollStage1, 76, "Шаг B: Подпись и установка Raw Stage 1 (kmutil configure-boot --raw)...")
            let kmArgs = [
                "configure-boot",
                "-c", verifiedPayloadURL.path,
                "--raw",
                "--entry-point", "2048",
                "--lowest-virtual-address", "0",
                "-v", volumePath
            ]
            onLog("[CMD] \(kmutilPath) \(kmArgs.joined(separator: " "))")
            let kmRes = try PTYProcessRunner.runInteractivePTY(
                executable: kmutilPath,
                arguments: kmArgs,
                username: username,
                password: password,
                maxPasswordPrompts: 2,
                timeoutSeconds: 600,
                onLogChunk: { line in onLog("  [kmutil] \(line)") }
            )
            guard kmRes.succeeded else {
                throw RecoveryError.kmutilConfigureBootFailed(
                    detail: "exit \(kmRes.exitCode): \(summarizeFailure(kmRes.combinedOutput))"
                )
            }
            onLog("[OK] Step B passed: Raw Stage 1 enrolled via kmutil configure-boot --raw.")
        }

        // ------------------------------------------------------------------
        // STEP C: Finalize Volume (.IAPhysicalMedia, SystemVersion.plist, bless)
        // ------------------------------------------------------------------
        onProgress(.finalize, 92, "Шаг C: Финализация тома и отключение автозапуска Recovery...")
        try finalizeVolume(volumeURL: volumeURL, onLog: onLog)

        Darwin.sync()
        onProgress(.finalize, 100, "Готово! Нажмите Перезагрузить для запуска AsiWin / Windows 11")
        onLog("=== AsiWin Recovery Enrollment COMPLETE ===")
    }

    // MARK: - Sub-operations

    private struct DiskutilInfo {
        let volumeName: String
        let volumeUUID: String
        let groupUUID: String
    }

    private static func inspectDiskutilVolume(volumePath: String, onLog: (String) -> Void) throws -> DiskutilInfo {
        let res = try PTYProcessRunner.runStandard(
            executable: diskutilPath,
            arguments: ["info", "-plist", volumePath],
            timeoutSeconds: 30
        )
        onLog("[CMD] \(diskutilPath) info -plist \(volumePath) -> exit \(res.exitCode)")
        guard res.succeeded else {
            throw RecoveryError.volumeVerificationFailed(
                detail: "diskutil info завершился с ошибкой \(res.exitCode): \(res.combinedOutput)"
            )
        }
        guard let plist = try? PropertyListSerialization.propertyList(from: res.rawStdoutData, options: [], format: nil),
              let dict = plist as? [String: Any] else {
            throw RecoveryError.volumeVerificationFailed(detail: "Не удалось разобрать plist от diskutil info.")
        }
        let volName = (dict["VolumeName"] as? String) ?? ""
        let volUUID = (dict["VolumeUUID"] as? String) ?? ""
        let groupUUID = (dict["APFSVolumeGroupID"] as? String) ?? ""
        guard !volUUID.isEmpty, !groupUUID.isEmpty else {
            throw RecoveryError.volumeVerificationFailed(
                detail: "diskutil info не вернул VolumeUUID (\(volUUID)) или APFSVolumeGroupID (\(groupUUID))."
            )
        }
        return DiskutilInfo(volumeName: volName, volumeUUID: volUUID, groupUUID: groupUUID)
    }

    private static func configurePermissivePolicy(
        groupUUID: String,
        username: String,
        password: String,
        onLog: @escaping (String) -> Void
    ) throws {
        // Primary: explicit supported Apple flags verified via `bputil -h` (`-nc -v <VGID> -u <user> -p <pass>`).
        onLog("[CMD] \(bputilPath) -nc -v \(groupUUID) -u \(username) -p ********")
        let primary = try PTYProcessRunner.runInteractivePTY(
            executable: bputilPath,
            arguments: ["-nc", "-v", groupUUID, "-u", username, "-p", password],
            username: username,
            password: password,
            maxPasswordPrompts: 1,
            timeoutSeconds: 90,
            onLogChunk: { line in onLog("  [bputil] \(line)") }
        )
        if primary.succeeded {
            return
        }

        // Only fall back to interactive prompt mode if CLI flags themselves were rejected (avoid SEP password lockout!).
        let lowerOut = primary.combinedOutput.lowercased()
        let flagError = lowerOut.contains("unrecognized option")
            || lowerOut.contains("unknown option")
            || lowerOut.contains("invalid option")
            || lowerOut.contains("illegal option")
            || (lowerOut.contains("usage:") && !lowerOut.contains("password"))

        if flagError {
            onLog("[WARN] bputil rejected -u/-p flags; falling back to interactive PTY prompt mode...")
            onLog("[CMD] \(bputilPath) -nc -v \(groupUUID) (interactive PTY)")
            let fallback = try PTYProcessRunner.runInteractivePTY(
                executable: bputilPath,
                arguments: ["-nc", "-v", groupUUID],
                username: username,
                password: password,
                maxPasswordPrompts: 1,
                timeoutSeconds: 90,
                onLogChunk: { line in onLog("  [bputil] \(line)") }
            )
            if fallback.succeeded {
                return
            }
            throw RecoveryError.bputilFailed(
                detail: "exit \(fallback.exitCode): \(summarizeFailure(fallback.combinedOutput))"
            )
        }

        throw RecoveryError.bputilFailed(
            detail: "exit \(primary.exitCode): \(summarizeFailure(primary.combinedOutput))"
        )
    }

    static func verifyPermissiveAndCTRRDisabled(_ output: String) -> Bool {
        let lower = output.lowercased()
        guard lower.contains("permissive") else { return false }
        for rawLine in lower.split(whereSeparator: \.isNewline) {
            let line = String(rawLine)
            if line.contains("ctrr") && line.contains("disabled") {
                return true
            }
        }
        return false
    }

    private static func finalizeVolume(volumeURL: URL, onLog: (String) -> Void) throws {
        let fm = FileManager.default
        let volumePath = volumeURL.path

        // 0. Re-remount target System volume read-write right after kmutil configure-boot
        //    (kmutil can remount the target volume read-only during boot object enrollment)
        let remountRes = try PTYProcessRunner.runStandard(
            executable: mountPath,
            arguments: ["-u", "-w", volumePath],
            timeoutSeconds: 30
        )
        onLog("[CMD] \(mountPath) -u -w \(volumePath) -> exit \(remountRes.exitCode)")
        if !remountRes.succeeded {
            if !fm.isWritableFile(atPath: volumePath) {
                throw RecoveryError.remountFailed(
                    volumePath: volumePath,
                    detail: remountRes.combinedOutput.trimmingCharacters(in: .whitespacesAndNewlines)
                )
            }
            onLog("[WARN] post-kmutil mount -u -w returned \(remountRes.exitCode), but volume is already writable; continuing.")
        } else {
            onLog("[OK] Target System volume remounted read-write for finalization.")
        }

        // 1. Disable .IAPhysicalMedia so next boot launches the enrolled Stage 1 instead of Recovery GUI
        let iapmActive = volumeURL.appendingPathComponent(".IAPhysicalMedia")
        let iapmDisabled = volumeURL.appendingPathComponent("IAPhysicalMedia-disabled.plist")
        if fm.fileExists(atPath: iapmActive.path) {
            do {
                if fm.fileExists(atPath: iapmDisabled.path) {
                    try fm.removeItem(at: iapmDisabled)
                }
                try fm.moveItem(at: iapmActive, to: iapmDisabled)
                onLog("[OK] Renamed .IAPhysicalMedia -> IAPhysicalMedia-disabled.plist")
            } catch {
                throw RecoveryError.finalizationFailed(
                    detail: "Не удалось переименовать .IAPhysicalMedia: \(error.localizedDescription)"
                )
            }
        } else {
            onLog("[INFO] .IAPhysicalMedia already absent (already disabled).")
        }

        // 2. Restore SystemVersion-disabled.plist -> SystemVersion.plist if present
        let coreServices = volumeURL.appendingPathComponent("System/Library/CoreServices")
        let sysVerDisabled = coreServices.appendingPathComponent("SystemVersion-disabled.plist")
        let sysVerActive = coreServices.appendingPathComponent("SystemVersion.plist")
        if fm.fileExists(atPath: sysVerDisabled.path) {
            do {
                if fm.fileExists(atPath: sysVerActive.path) {
                    try fm.removeItem(at: sysVerActive)
                }
                try fm.moveItem(at: sysVerDisabled, to: sysVerActive)
                onLog("[OK] Restored SystemVersion-disabled.plist -> SystemVersion.plist")
            } catch {
                throw RecoveryError.finalizationFailed(
                    detail: "Не удалось восстановить SystemVersion.plist: \(error.localizedDescription)"
                )
            }
        } else {
            onLog("[INFO] SystemVersion-disabled.plist not present; skipping restore.")
        }

        // 3. Best-effort bless --mount <volume> --setBoot --nextonly
        onLog("[CMD] \(blessPath) --mount \(volumeURL.path) --setBoot --nextonly")
        do {
            let blessRes = try PTYProcessRunner.runStandard(
                executable: blessPath,
                arguments: ["--mount", volumeURL.path, "--setBoot", "--nextonly"],
                timeoutSeconds: 30
            )
            if blessRes.succeeded {
                onLog("[OK] bless --setBoot --nextonly succeeded.")
            } else {
                onLog("[WARN] bless --setBoot --nextonly exited \(blessRes.exitCode) (non-fatal): \(summarizeFailure(blessRes.combinedOutput))")
            }
        } catch {
            onLog("[WARN] bless skipped (non-fatal): \(error.localizedDescription)")
        }
    }

    // MARK: - Preview Simulation (Zero Disk Mutation)

    private static func runPreviewSimulation(
        context: EnrollmentContext,
        username: String,
        onProgress: @escaping (EnrollmentPhase, Double, String) -> Void,
        onLog: @escaping (String) -> Void
    ) {
        let cfg = context.config
        onLog("=== [PREVIEW MODE] Simulating AsiWin Recovery Enrollment (no disk mutations) ===")
        onLog("[PREVIEW] Volume: \(cfg.volumeName) (\(context.volumeURL.path))")
        onLog("[PREVIEW] SystemUUID=\(cfg.normalizedSystemUUID) GroupUUID=\(cfg.normalizedGroupUUID)")

        onProgress(.preflight, 15, "[PREVIEW] Проверка 1TR RecoveryOS, diskutil UUID и SHA-256...")
        usleep(350_000)
        onLog("[PREVIEW][OK] Gate 1: RecoveryOS sentinel & euid == 0 (simulated)")
        onLog("[PREVIEW][OK] Gate 2: VolumeUUID & APFSVolumeGroupID verified; Macintosh HD untouched (simulated)")
        onLog("[PREVIEW][OK] Gate 3: Paired One True RecoveryOS confirmed (simulated)")
        onLog("[PREVIEW][OK] Gate 4: Stage 1 SHA-256 verified via CommonCrypto CC_SHA256 (simulated)")
        onLog("[PREVIEW][OK] Gate 5: mount -u -w <volume> (simulated)")

        onProgress(.securityPolicy, 45, "[PREVIEW] Настройка Permissive Security и отключение CTRR...")
        usleep(400_000)
        onLog("[PREVIEW][CMD] bputil -nc -v \(cfg.normalizedGroupUUID) -u \(username) -p ********")
        onLog("[PREVIEW][OK] LocalPolicy verified: Permissive Security + Kernel CTRR Status: Disabled")

        onProgress(.enrollStage1, 75, "[PREVIEW] Регистрация Stage 1 (\(cfg.bootMode.displayName))...")
        usleep(450_000)
        if cfg.bootMode == .macho {
            let targetSz = MachOExpander.targetTextExecSize(
                stage1SlotMiB: cfg.resolvedStage1SlotMiB,
                executeWindowMiB: cfg.resolvedExecuteWindowMiB
            )
            onLog("[PREVIEW][OK] Sparse Mach-O __TEXT_EXEC target = \(targetSz) bytes (kcbz == 0)")
            onLog("[PREVIEW][CMD] kmutil configure-boot -c <stage1-ctxr.macho> --compress -v <volume>")
        } else {
            onLog("[PREVIEW][CMD] kmutil configure-boot -c <stage1.bin> --raw --entry-point 2048 --lowest-virtual-address 0 -v <volume>")
        }

        onProgress(.finalize, 95, "[PREVIEW] Финализация .IAPhysicalMedia и bless --nextonly...")
        usleep(300_000)
        onLog("[PREVIEW][OK] Renamed .IAPhysicalMedia -> IAPhysicalMedia-disabled.plist (simulated)")
        onLog("[PREVIEW][OK] bless --mount <volume> --setBoot --nextonly (simulated)")

        onProgress(.finalize, 100, "Готово! Нажмите Перезагрузить для запуска AsiWin / Windows 11")
        onLog("=== [PREVIEW MODE] Simulation Complete ===")
    }

    // MARK: - Reboot & Terminal Helpers

    static func performReboot(previewMode: Bool, onLog: (String) -> Void) {
        if previewMode {
            onLog("[PREVIEW] Кнопка «Перезагрузить» нажата — в реальном 1TR будет выполнен /sbin/reboot.")
            return
        }
        onLog("[CMD] \(rebootPath)")
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: rebootPath)
        proc.arguments = []
        do {
            try proc.run()
        } catch {
            onLog("[ERROR] Failed to execute \(rebootPath): \(error.localizedDescription)")
        }
    }

    static func openTerminal(onLog: (String) -> Void) {
        let termPath = terminalExecutablePath
        guard FileManager.default.isExecutableFile(atPath: termPath) else {
            onLog("[WARN] Terminal executable not found at \(termPath)")
            return
        }
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: termPath)
        proc.arguments = []
        do {
            try proc.run()
            onLog("[INFO] Launched Terminal.app")
        } catch {
            onLog("[ERROR] Failed to launch Terminal.app: \(error.localizedDescription)")
        }
    }

    private static func summarizeFailure(_ output: String) -> String {
        let lines = output
            .split(whereSeparator: \.isNewline)
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .filter { !$0.isEmpty }
        if lines.isEmpty { return "нет вывода" }
        return lines.suffix(4).joined(separator: " | ")
    }
}
