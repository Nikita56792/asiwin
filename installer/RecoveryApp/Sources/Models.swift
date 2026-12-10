// Models.swift - Configuration schema, validation, and state models for AsiWin Recovery.
// SPDX-License-Identifier: MIT

import Foundation

enum BootMode: String, Codable {
    case macho
    case raw

    var displayName: String {
        switch self {
        case .macho:
            return "Mach-O + CTXR (M4/M5/M6)"
        case .raw:
            return "Raw Binary (M1–M3)"
        }
    }
}

struct InstallConfig: Codable {
    let schema: Int
    let volumeName: String
    let systemUUID: String
    let groupUUID: String
    let protectedMacOSGroupUUID: String?
    let espUUID: String?
    let bootMode: BootMode
    let executeWindowMiB: Int?
    let stage1SlotMiB: Int?
    let stage1RelPath: String
    let stage1Sha256: String
    let stage1ExpandedRelPath: String?
    let stage1ExpandedSha256: String?
    let ownerShortName: String?

    var normalizedSystemUUID: String {
        systemUUID.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
    }

    var normalizedGroupUUID: String {
        groupUUID.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
    }

    var normalizedProtectedMacOSGroupUUID: String {
        (protectedMacOSGroupUUID ?? "").trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
    }

    var normalizedEspUUID: String {
        (espUUID ?? "").trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
    }

    var resolvedExecuteWindowMiB: Int {
        executeWindowMiB ?? 128
    }

    var resolvedStage1SlotMiB: Int {
        stage1SlotMiB ?? 16
    }

    var normalizedStage1Sha256: String {
        stage1Sha256.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    }

    var trimmedStage1RelPath: String {
        stage1RelPath.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    var trimmedStage1ExpandedRelPath: String? {
        guard let raw = stage1ExpandedRelPath?.trimmingCharacters(in: .whitespacesAndNewlines),
              !raw.isEmpty else {
            return nil
        }
        return raw
    }

    var normalizedStage1ExpandedSha256: String? {
        guard let raw = stage1ExpandedSha256?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased(),
              !raw.isEmpty else {
            return nil
        }
        return raw
    }

    var trimmedOwnerShortName: String? {
        guard let raw = ownerShortName?.trimmingCharacters(in: .whitespacesAndNewlines),
              !raw.isEmpty else {
            return nil
        }
        return raw
    }

    static let protectedVolumeNamesLower: Set<String> = [
        "macintosh hd",
        "macintosh hd - data",
        "preboot",
        "recovery",
        "vm",
        "iscpreboot"
    ]

    static func isValidUUID(_ value: String) -> Bool {
        UUID(uuidString: value) != nil
    }

    static func isValidSha256(_ value: String) -> Bool {
        guard value.count == 64 else { return false }
        for scalar in value.unicodeScalars {
            let v = scalar.value
            let isDigit = (0x30...0x39).contains(v)
            let isLowerHex = (0x61...0x66).contains(v)
            let isUpperHex = (0x41...0x46).contains(v)
            if !(isDigit || isLowerHex || isUpperHex) {
                return false
            }
        }
        return true
    }

    static func isSafeRelativePath(_ relPath: String) -> Bool {
        if relPath.isEmpty || relPath.hasPrefix("/") || relPath.contains("\0") {
            return false
        }
        let components = relPath.split(separator: "/", omittingEmptySubsequences: false)
        for comp in components {
            if comp == ".." || comp == "." || comp.isEmpty {
                return false
            }
        }
        return true
    }

    func validate() -> [String] {
        var issues: [String] = []

        if schema != 1 {
            issues.append("Unsupported install-config.json schema \(schema) (expected 1).")
        }

        let trimmedName = volumeName.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmedName.isEmpty {
            issues.append("volumeName must not be empty.")
        } else if Self.protectedVolumeNamesLower.contains(trimmedName.lowercased()) {
            issues.append("SAFETY REFUSAL: volumeName '\(trimmedName)' is a protected macOS volume.")
        }

        if !Self.isValidUUID(normalizedSystemUUID) {
            issues.append("systemUUID '\(systemUUID)' is not a valid UUID.")
        }
        if !Self.isValidUUID(normalizedGroupUUID) {
            issues.append("groupUUID '\(groupUUID)' is not a valid UUID.")
        }
        if !normalizedProtectedMacOSGroupUUID.isEmpty {
            if !Self.isValidUUID(normalizedProtectedMacOSGroupUUID) {
                issues.append("protectedMacOSGroupUUID '\(normalizedProtectedMacOSGroupUUID)' is not a valid UUID.")
            } else if normalizedGroupUUID == normalizedProtectedMacOSGroupUUID {
                issues.append("SAFETY REFUSAL: groupUUID matches protectedMacOSGroupUUID (Macintosh HD).")
            }
        }
        if !normalizedEspUUID.isEmpty && !Self.isValidUUID(normalizedEspUUID) {
            issues.append("espUUID '\(normalizedEspUUID)' is not a valid UUID.")
        }

        if resolvedExecuteWindowMiB < 1 || resolvedExecuteWindowMiB > 1024 {
            issues.append("executeWindowMiB (\(resolvedExecuteWindowMiB)) must be between 1 and 1024.")
        }
        if resolvedStage1SlotMiB < 1 || resolvedStage1SlotMiB > 256 {
            issues.append("stage1SlotMiB (\(resolvedStage1SlotMiB)) must be between 1 and 256.")
        }

        if !Self.isSafeRelativePath(trimmedStage1RelPath) {
            issues.append("stage1RelPath '\(stage1RelPath)' must be a safe relative path without '..' or leading '/'.")
        }
        if !Self.isValidSha256(normalizedStage1Sha256) {
            issues.append("stage1Sha256 must be a valid 64-character hex SHA-256 digest.")
        }

        if let expRel = trimmedStage1ExpandedRelPath, !Self.isSafeRelativePath(expRel) {
            issues.append("stage1ExpandedRelPath '\(expRel)' must be a safe relative path without '..' or leading '/'.")
        }
        if let expHash = normalizedStage1ExpandedSha256, !Self.isValidSha256(expHash) {
            issues.append("stage1ExpandedSha256 must be a valid 64-character hex SHA-256 digest when provided.")
        }

        return issues
    }

    static func load(from url: URL) throws -> InstallConfig {
        let data: Data
        do {
            data = try Data(contentsOf: url)
        } catch {
            throw RecoveryError.configLoadFailed(path: url.path, detail: error.localizedDescription)
        }
        let decoder = JSONDecoder()
        let config: InstallConfig
        do {
            config = try decoder.decode(InstallConfig.self, from: data)
        } catch {
            throw RecoveryError.configLoadFailed(path: url.path, detail: error.localizedDescription)
        }
        let issues = config.validate()
        if !issues.isEmpty {
            throw RecoveryError.configInvalid(issues: issues)
        }
        return config
    }

    static func previewSample() -> InstallConfig {
        InstallConfig(
            schema: 1,
            volumeName: "Windows 11",
            systemUUID: "11111111-2222-4333-8444-555555555555",
            groupUUID: "22222222-3333-4444-8555-666666666666",
            protectedMacOSGroupUUID: "AAAAAAAA-BBBB-4CCC-8DDD-EEEEEEEEEEEE",
            espUUID: "33333333-4444-4555-8666-777777777777",
            bootMode: .macho,
            executeWindowMiB: 128,
            stage1SlotMiB: 16,
            stage1RelPath: "AsiWinRecovery/Payloads/stage1.macho",
            stage1Sha256: String(repeating: "a", count: 64),
            stage1ExpandedRelPath: "AsiWinRecovery/Payloads/stage1-ctxr.macho",
            stage1ExpandedSha256: nil,
            ownerShortName: "admin"
        )
    }
}

enum SafePathResolver {
    /// Resolve `relativePath` strictly inside `volumeURL`, rejecting path traversal, symlinks escaping the volume, and `/dev/` targets.
    static func resolve(relativePath: String, under volumeURL: URL) throws -> URL {
        guard InstallConfig.isSafeRelativePath(relativePath) else {
            throw RecoveryError.unsafePath(path: relativePath, reason: "Invalid or unsafe relative path.")
        }
        let baseResolved = volumeURL.resolvingSymlinksInPath().standardizedFileURL
        let candidate = baseResolved.appendingPathComponent(relativePath).standardizedFileURL
        let basePrefix = baseResolved.path.hasSuffix("/") ? baseResolved.path : baseResolved.path + "/"

        guard candidate.path.hasPrefix(basePrefix) else {
            throw RecoveryError.unsafePath(path: candidate.path, reason: "Path escapes target volume root.")
        }
        if candidate.path.hasPrefix("/dev/") {
            throw RecoveryError.unsafePath(path: candidate.path, reason: "Device paths are forbidden.")
        }

        // If the target already exists, verify its symlink-resolved location stays inside volumeURL.
        if FileManager.default.fileExists(atPath: candidate.path) {
            let finalResolved = candidate.resolvingSymlinksInPath().standardizedFileURL
            if !finalResolved.path.hasPrefix(basePrefix) || finalResolved.path.hasPrefix("/dev/") {
                throw RecoveryError.unsafePath(
                    path: finalResolved.path,
                    reason: "Symlink target escapes target volume root."
                )
            }
            return finalResolved
        }

        // Verify existing parent directory does not escape via symlink.
        let parentResolved = candidate.deletingLastPathComponent().resolvingSymlinksInPath().standardizedFileURL
        let parentPath = parentResolved.path
        if parentPath != baseResolved.path && !parentPath.hasPrefix(basePrefix) {
            throw RecoveryError.unsafePath(
                path: parentPath,
                reason: "Parent directory symlink escapes target volume root."
            )
        }
        return candidate
    }
}

enum EnrollmentPhase: Int, CaseIterable {
    case preflight = 0
    case securityPolicy = 1
    case enrollStage1 = 2
    case finalize = 3

    var title: String {
        switch self {
        case .preflight:
            return "Проверка 1TR RecoveryOS, тома и SHA-256"
        case .securityPolicy:
            return "Настройка Permissive Security и CTRR (bputil)"
        case .enrollStage1:
            return "Регистрация Stage 1 загрузчика (kmutil)"
        case .finalize:
            return "Финализация тома и подготовка перезагрузки"
        }
    }
}

enum RecoveryError: Error, LocalizedError {
    case configLoadFailed(path: String, detail: String)
    case configInvalid(issues: [String])
    case unsafePath(path: String, reason: String)
    case notInRecoveryOS(detail: String)
    case volumeVerificationFailed(detail: String)
    case protectedMacOSRefusal(detail: String)
    case notPairedOneTrueRecovery(volumeName: String, rawOutput: String)
    case payloadMissing(path: String)
    case payloadHashMismatch(path: String, expected: String, actual: String)
    case remountFailed(volumePath: String, detail: String)
    case invalidCredentials(detail: String)
    case bputilFailed(detail: String)
    case bputilVerificationFailed(detail: String)
    case machOExpansionFailed(detail: String)
    case kmutilInspectFailed(detail: String)
    case kmutilConfigureBootFailed(detail: String)
    case finalizationFailed(detail: String)
    case processLaunchFailed(executable: String, detail: String)

    var errorDescription: String? {
        switch self {
        case .configLoadFailed(let path, let detail):
            return "Не удалось загрузить конфигурацию \(path): \(detail)\nFailed to load install-config.json: \(detail)"
        case .configInvalid(let issues):
            return "Некорректная конфигурация install-config.json:\n• " + issues.joined(separator: "\n• ")
        case .unsafePath(let path, let reason):
            return "ОТКАЗ БЕЗОПАСНОСТИ: небезопасный путь '\(path)' (\(reason))."
        case .notInRecoveryOS(let detail):
            return "ОТКАЗ БЕЗОПАСНОСТИ: \(detail)\nЗапускайте AsiWin Recovery только внутри Apple Silicon 1TR RecoveryOS."
        case .volumeVerificationFailed(let detail):
            return "ОТКАЗ БЕЗОПАСНОСТИ: несовпадение целевого тома — \(detail)"
        case .protectedMacOSRefusal(let detail):
            return "ОТКАЗ БЕЗОПАСНОСТИ (защита Macintosh HD): \(detail)"
        case .notPairedOneTrueRecovery(let volumeName, _):
            return """
            Система загружена НЕ в парный режим One True RecoveryOS (1TR) для тома «\(volumeName)».
            Выключите Mac полностью, подождите 10 секунд, зажмите и удерживайте кнопку питания до появления «Загрузка параметров запуска», затем нажмите на «\(volumeName)» (НЕ «Параметры» / Options!).

            Not in paired 1TR RecoveryOS for "\(volumeName)".
            Shut down completely, wait 10s, hold Power until "Loading startup options", then click "\(volumeName)" (NOT Options).
            """
        case .payloadMissing(let path):
            return "Не найден файл Stage 1 загрузчика: \(path)"
        case .payloadHashMismatch(let path, let expected, let actual):
            return "ОТКАЗ БЕЗОПАСНОСТИ: несовпадение SHA-256 для \(path)\nОжидалось: \(expected)\nФактически: \(actual)"
        case .remountFailed(let volumePath, let detail):
            return "Не удалось перемонтировать том \(volumePath) на запись (mount -u -w): \(detail)"
        case .invalidCredentials(let detail):
            return detail
        case .bputilFailed(let detail):
            return "Ошибка bputil при настройке Permissive Security / CTRR: \(detail)"
        case .bputilVerificationFailed(let detail):
            return "Проверка политики bputil не прошла: \(detail)"
        case .machOExpansionFailed(let detail):
            return "Ошибка sparse-расширения Mach-O (__TEXT_EXEC): \(detail)"
        case .kmutilInspectFailed(let detail):
            return "Проверка Mach-O через kmutil inspect не прошла: \(detail)"
        case .kmutilConfigureBootFailed(let detail):
            return "Ошибка kmutil configure-boot: \(detail)"
        case .finalizationFailed(let detail):
            return "Ошибка финализации тома: \(detail)"
        case .processLaunchFailed(let executable, let detail):
            return "Не удалось запустить \(executable): \(detail)"
        }
    }
}

struct LaunchOptions {
    var showHelp: Bool = false
    var previewMode: Bool = false
    var checkConfigPath: String? = nil
    var checkConfigRequested: Bool = false
    var volumeOverridePath: String? = nil
    var expandMachOInput: String? = nil
    var expandMachOOutput: String? = nil
    var expandWindowMiB: Int = 128
    var expandSlotMiB: Int = 16
    var ignoredLaunchArguments: [String] = []

    /// Parse CLI arguments while silently ignoring any unknown flags or positional values
    /// passed by macOS Recovery Springboard (`Recovery Springboard.app`) or LaunchServices.
    static func parseArguments(_ args: [String]) -> (LaunchOptions, String?) {
        var opts = LaunchOptions()
        var i = 1
        while i < args.count {
            let arg = args[i]
            switch arg {
            case "-h", "--help":
                opts.showHelp = true
            case "--preview":
                opts.previewMode = true
            case "--check-config":
                opts.checkConfigRequested = true
                if i + 1 < args.count && !args[i + 1].hasPrefix("-") {
                    i += 1
                    opts.checkConfigPath = args[i]
                }
            case "--volume":
                guard i + 1 < args.count else { return (opts, "Missing path after --volume") }
                i += 1
                opts.volumeOverridePath = args[i]
            case "--expand-macho":
                guard i + 2 < args.count else { return (opts, "Usage: --expand-macho <input> <output>") }
                opts.expandMachOInput = args[i + 1]
                opts.expandMachOOutput = args[i + 2]
                i += 2
            case "--window-mib":
                guard i + 1 < args.count, let v = Int(args[i + 1]), v > 0 else {
                    return (opts, "Invalid integer for --window-mib")
                }
                i += 1
                opts.expandWindowMiB = v
            case "--slot-mib":
                guard i + 1 < args.count, let v = Int(args[i + 1]), v > 0 else {
                    return (opts, "Invalid integer for --slot-mib")
                }
                i += 1
                opts.expandSlotMiB = v
            default:
                // Never abort GUI startup on arguments injected by Recovery Springboard,
                // OSInstaller, or LaunchServices (e.g. -isFromSpringboard, -AppleLanguages, -psn_*, -l, paths).
                opts.ignoredLaunchArguments.append(arg)
            }
            i += 1
        }
        return (opts, nil)
    }
}
