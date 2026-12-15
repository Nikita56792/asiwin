import Foundation

public enum SafetyPolicy {
    public static let gibBytes: UInt64 = 1_073_741_824
    public static let mibBytes: UInt64 = 1_048_576
    public static let autoMaxWindowsGiB: Double = 128.0

    /// Symbolic dynamic slice tokens resolved at execution time inside `InstallPipeline.renderPrivilegedScript`
    /// (completely eliminating hardcoded `/dev/rdisk0s5` slice assumptions!).
    public static let dynamicTmpSliceToken = "ASIWIN_TMP_DEV"
    public static let dynamicWinEspSliceToken = "ASIWIN_WINESP_DEV"
    public static let dynamicEl2VaultSliceToken = "ASIWIN_VAULT_DEV"
    public static let dynamicWin11SliceToken = "ASIWIN_WIN11_DEV"
    public static let dynamicWin11RawDeviceToken = "/dev/rASIWIN_WIN11_DEV"

    private static let forbiddenShellTokens: [String] = [
        ";", "|", "&", "`", "$(", "\n", "\r", ">", "<", "\0"
    ]

    private static let protectedExactPaths: [String] = [
        "/Volumes/w11-dev/images/winram.img",
        "/Volumes/w11-dev/images/win11-arm64-installed.qcow2"
    ]

    private static let protectedRootPrefixes: [String] = [
        "/System",
        "/Preboot"
    ]

    private static let mutatingExecutables: Set<String> = [
        "rm", "dd", "cp", "mv", "diskutil", "newfs_msdos", "mkntfs",
        "kmutil", "chmod", "chown", "touch", "mkdir", "truncate", "rsync",
        "wimlib-imagex", "qemu-img", "asiwin-qcow2-raw", "tee"
    ]

    private static let shellExecutables: Set<String> = [
        "sh", "bash", "zsh", "dash", "fish", "csh", "tcsh"
    ]

    private static let forbiddenDiskutilSubcommands: Set<String> = [
        "erasedisk", "zerodisk", "randomdisk", "secureerase", "partitiondisk"
    ]

    private static let protectedVolumeNames: Set<String> = [
        "macintosh hd", "win11", "winesp", "asiwin", "asiwin_el2_vault",
        "a51e1200-ba07-4f7d-8c2a-e127a0170001",
        "preboot", "recovery", "vm", "system", "data"
    ]

    // MARK: - Partition Sizing Math (HASE 25 GiB Free Reserve Floor + Two-Stage Native GPT Layout)

    public static func computeStagingPartitionBytes(
        for image: WindowsImageInfo?,
        assets: AssetInventory? = nil
    ) -> UInt64 {
        let extraBorealisGiB: UInt64 = (assets?.borealisUmdDir != nil || assets?.appleAgxWddmPresent == true) ? 2 : 0
        guard let img = image else {
            return clampedStagingBytes((8 + extraBorealisGiB) * gibBytes)
        }
        switch img.kind {
        case .iso, .wim, .esd:
            let imgGiB = UInt64(ceil(Double(img.fileSizeBytes) / Double(gibBytes)))
            // Image + drivers + vendorfw + Unattend/WinPE (~3 GiB) + optional Borealis UMDs (~2 GiB)
            let neededGiB = max(8, imgGiB + 3 + extraBorealisGiB)
            return clampedStagingBytes(neededGiB * gibBytes)
        case .qcow2, .rawImg, .unknown:
            return clampedStagingBytes((8 + extraBorealisGiB) * gibBytes)
        }
    }

    public static func clampedStagingBytes(_ rawBytes: UInt64) -> UInt64 {
        min(max(rawBytes, PartitionPlan.minStagingBytes), PartitionPlan.maxStagingBytes)
    }

    public static func maxSafeWindowsGiB(
        for container: DiskContainerInfo?,
        stagingBytes: UInt64 = PartitionPlan.defaultStagingBytes,
        macOSVersion: String? = nil,
        includeEl2Vault: Bool = true
    ) -> Double {
        guard let container else { return 0.0 }
        let effectiveStaging = clampedStagingBytes(stagingBytes)
        let effectiveFree = container.effectiveFreeBytesAfterCleanup
        let reserve = PartitionPlan.minMacOSFreeReserveBytes
        guard effectiveFree > reserve else { return 0.0 }
        let logicalCarvable = effectiveFree - reserve
        let physicalCarvable = container.physicalShrinkableBytes ?? logicalCarvable
        let maxCarvable = min(logicalCarvable, physicalCarvable)
        let vaultBytes = includeEl2Vault ? PartitionPlan.defaultEl2VaultBytes : 0
        let stubBytes = PartitionPlan.recommendedStubOsBytes(forMacOSVersion: macOSVersion)
        let overhead = PartitionPlan.defaultWinEspBytes + vaultBytes + effectiveStaging + stubBytes
        guard maxCarvable > overhead else { return 0.0 }
        let availableForWin11 = min(maxCarvable - overhead, PartitionPlan.maxWindowsSizeBytes)
        return floor(Double(availableForWin11) / Double(gibBytes))
    }

    public static func computeAutoPartitionPlan(
        container: DiskContainerInfo,
        requestedWinGiB: Double?,
        autoSelect: Bool,
        stagingBytes: UInt64 = PartitionPlan.defaultStagingBytes,
        macOSVersion: String? = nil,
        includeEl2Vault: Bool = true
    ) -> PartitionPlan? {
        let reserve = PartitionPlan.minMacOSFreeReserveBytes
        let winEsp = PartitionPlan.defaultWinEspBytes
        let vaultBytes = includeEl2Vault ? PartitionPlan.defaultEl2VaultBytes : 0
        let stubOs = PartitionPlan.recommendedStubOsBytes(forMacOSVersion: macOSVersion)
        let effectiveStaging = clampedStagingBytes(stagingBytes)
        let minWin = PartitionPlan.minWindowsSizeBytes
        let effectiveTotal = container.effectiveTotalBytesAfterCleanup
        let effectiveFree = container.effectiveFreeBytesAfterCleanup

        guard effectiveFree >= reserve + winEsp + vaultBytes + effectiveStaging + stubOs + minWin else {
            return nil
        }

        let maxSafeGiB = maxSafeWindowsGiB(
            for: container,
            stagingBytes: effectiveStaging,
            macOSVersion: macOSVersion,
            includeEl2Vault: includeEl2Vault
        )
        let minSafeGiB = Double(minWin) / Double(gibBytes)
        guard maxSafeGiB >= minSafeGiB else {
            return nil
        }

        let chosenGiB: Double
        if autoSelect || requestedWinGiB == nil {
            if maxSafeGiB >= 90.0 {
                chosenGiB = 64.0
            } else if maxSafeGiB >= 60.0 {
                chosenGiB = 55.0
            } else {
                chosenGiB = min(max(floor(maxSafeGiB), minSafeGiB), autoMaxWindowsGiB)
            }
        } else {
            let requested = floor(requestedWinGiB ?? minSafeGiB)
            chosenGiB = min(max(requested, minSafeGiB), maxSafeGiB)
        }

        let win11Bytes = UInt64(chosenGiB) * gibBytes
        guard win11Bytes >= minWin, win11Bytes <= PartitionPlan.maxWindowsSizeBytes else { return nil }

        let totalCarved = effectiveStaging + winEsp + vaultBytes + win11Bytes + stubOs
        guard effectiveFree >= totalCarved + reserve,
              effectiveTotal > totalCarved else {
            return nil
        }

        if let physicalCarvable = container.physicalShrinkableBytes, totalCarved > physicalCarvable {
            return nil
        }

        let targetMacOSBytes = effectiveTotal - totalCarved
        let remainingFree = effectiveFree - totalCarved
        guard remainingFree >= reserve else { return nil }

        return PartitionPlan(
            apfsPhysicalStore: container.apfsPhysicalStore,
            targetVolumeName: container.volumeName,
            currentContainerBytes: effectiveTotal,
            targetMacOSContainerBytes: targetMacOSBytes,
            winEspBytes: winEsp,
            el2VaultBytes: vaultBytes,
            el2VaultVolumeName: PartitionPlan.el2VaultVolumeName,
            win11Bytes: win11Bytes,
            stagingBytes: effectiveStaging,
            stagingVolumeName: PartitionPlan.stagingVolumeName,
            stagingFormat: PartitionPlan.defaultStagingFormat,
            stubOsBytes: stubOs,
            stubOsVolumeName: PartitionPlan.stubOsVolumeName,
            stubOsFormat: PartitionPlan.stubOsFormat,
            macOSRemainingFreeBytes: remainingFree,
            isAutoSelected: autoSelect
        )
    }

    // MARK: - Command Safety Validation

    public static func validateCommandSafety(_ cmd: PlannedCommand) -> Bool {
        let exe = cmd.executable.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !exe.isEmpty, exe.hasPrefix("/") else { return false }

        let exeName = URL(fileURLWithPath: exe).lastPathComponent.lowercased()

        // Reject shell metacharacters, quotes, tabs, and path traversal in executable.
        // Spaces in parent bundle directories (e.g. "AsiWin Installer.app" or "Samsung SSD")
        // are allowed ONLY for our embedded first-party helper binary (`asiwin-qcow2-raw`).
        if containsForbiddenShellToken(exe) || containsPathTraversal(exe) ||
            exe.contains("'") || exe.contains("\"") || exe.contains("\t") {
            return false
        }
        if exe.contains(" ") && exeName != "asiwin-qcow2-raw" {
            return false
        }

        // Disallow raw shell wrappers (`sh -c ...`) in planned commands
        if shellExecutables.contains(exeName) {
            return false
        }

        // Reject shell metacharacters and path traversal in every argument
        for arg in cmd.arguments {
            if containsForbiddenShellToken(arg) || containsPathTraversal(arg) {
                return false
            }
        }

        let isMutating = cmd.destructive || mutatingExecutables.contains(exeName)

        // Identify write-target arguments for fine-grained checks
        let writeTargets = extractWriteTargetArguments(exeName: exeName, arguments: cmd.arguments)
        for target in writeTargets {
            if isProtectedPath(target) {
                return false
            }
        }

        // For any destructive or mutating command, also block /System, /Preboot, source/, and winram.img anywhere
        if isMutating {
            for arg in cmd.arguments {
                let candidate = extractPathValue(from: arg)
                if isStrictlyForbiddenInMutatingCommand(candidate) {
                    return false
                }
                // For commands other than read-source QCOW2 converters, block win11-arm64-installed.qcow2 too
                if exeName != "qemu-img" && exeName != "asiwin-qcow2-raw" && isProtectedExactFile(candidate) {
                    return false
                }
            }
        }

        // Even non-destructive commands must never target /System, /Preboot, or source/ via output flags
        for (idx, arg) in cmd.arguments.enumerated() {
            if (arg == "--out" || arg == "-o" || arg == "--output"), idx + 1 < cmd.arguments.count {
                if isProtectedPath(cmd.arguments[idx + 1]) {
                    return false
                }
            }
            if arg.hasPrefix("of=") {
                let outPath = String(arg.dropFirst(3))
                if isProtectedPath(outPath) {
                    return false
                }
            }
        }

        // Guard kmutil configure-boot: Apple 1TR kmutil REJECTS NTFS (/Volumes/WIN11) and must NEVER target Macintosh HD
        if exeName == "kmutil" {
            for (idx, arg) in cmd.arguments.enumerated() where arg == "-v" && idx + 1 < cmd.arguments.count {
                let targetVol = normalizePath(cmd.arguments[idx + 1])
                if targetVol != StubOSManager.stubMountPoint {
                    return false
                }
            }
        }

        // Guard dangerous diskutil operations (whole-disk erasures, APFS deletions, or erasing protected volumes)
        if exeName == "diskutil", let sub = cmd.arguments.first?.lowercased() {
            if forbiddenDiskutilSubcommands.contains(sub) {
                return false
            }
            if sub == "apfs", cmd.arguments.count >= 2 {
                let apfsSub = cmd.arguments[1].lowercased()
                if apfsSub == "deletecontainer" || apfsSub == "deletevolume" || apfsSub == "deletevolumegroup" {
                    return false
                }
            }
            if sub == "erasevolume" {
                for arg in cmd.arguments.dropFirst() {
                    let norm = normalizePath(arg).lowercased()
                    let unpercent = norm.trimmingCharacters(in: CharacterSet(charactersIn: "%"))
                    let leaf = URL(fileURLWithPath: norm).lastPathComponent.lowercased()
                    if protectedVolumeNames.contains(norm) ||
                        protectedVolumeNames.contains(unpercent) ||
                        protectedVolumeNames.contains(leaf) {
                        return false
                    }
                    // Never allow erasing Apple Silicon internal macOS system slices (disk0s1..3)
                    if leaf == "disk0s1" || leaf == "disk0s2" || leaf == "disk0s3" {
                        return false
                    }
                }
            }
        }

        return true
    }

    public static func validateReclaimCommandSafety(
        _ cmd: PlannedCommand,
        staging: StagingPartitionInfo,
        expectedStagingGuid: String? = nil,
        protectedGuids: Set<String> = []
    ) -> Bool {
        guard validateCommandSafety(cmd) else { return false }

        // Staging target MUST be strictly ASIWIN_TMP, pass GUID & protected-partition verification,
        // and NEVER be the APFS store or any disk0s1..3 system slice.
        let verification = StagingReclaimManager.verifySafeReclaimTarget(
            staging: staging,
            expectedStagingGuid: expectedStagingGuid,
            protectedGuids: protectedGuids,
            requireCompletionMarker: false
        )
        guard verification.isSafeToReclaim else { return false }

        let exe = cmd.executable.trimmingCharacters(in: .whitespacesAndNewlines)
        switch exe {
        case "/usr/sbin/diskutil":
            guard let sub = cmd.arguments.first else { return false }
            switch sub {
            case "info":
                return cmd.arguments.count == 2 && cmd.arguments[1] == staging.deviceIdentifier
            case "list":
                return cmd.arguments.count == 2 && cmd.arguments[1] == staging.physicalDisk
            case "eraseVolume":
                // ONLY exact non-destructive-to-macOS free-space erase of the verified ASIWIN_TMP slice
                return cmd.arguments.count == 4 &&
                    cmd.arguments[1] == "free" &&
                    cmd.arguments[2] == "none" &&
                    cmd.arguments[3] == staging.deviceIdentifier
            case "apfs":
                // ONLY expanding the verified APFS container store back to full available space ("0")
                return cmd.arguments.count == 4 &&
                    cmd.arguments[1] == "resizeContainer" &&
                    cmd.arguments[2] == staging.apfsPhysicalStore &&
                    cmd.arguments[3] == "0"
            default:
                return false
            }

        case "/bin/launchctl":
            guard cmd.arguments.count == 3,
                  cmd.arguments[0] == "bootout",
                  (cmd.arguments[1].hasPrefix("gui/") || cmd.arguments[1] == "system") else {
                return false
            }
            let plistPath = normalizePath(cmd.arguments[2])
            return plistPath.hasSuffix("/\(StagingReclaimManager.launchAgentLabel).plist")

        case "/bin/rm":
            guard cmd.arguments.count == 2, cmd.arguments[0] == "-f" else { return false }
            let target = normalizePath(cmd.arguments[1])
            return target.hasSuffix("/\(StagingReclaimManager.launchAgentLabel).plist") ||
                target.hasSuffix("/\(StagingReclaimManager.reclaimScriptFileName)")

        default:
            return false
        }
    }

    private static func isPartitionSliceIdentifier(_ dev: String) -> Bool {
        dev.range(of: #"^disk\d+s\d+$"#, options: .regularExpression) != nil
    }

    public static func buildReclaimPlan(
        staging: StagingPartitionInfo,
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser
    ) -> [PlannedCommand] {
        var commands: [PlannedCommand] = []
        let plistPath = StagingReclaimManager.launchAgentPlistURL(homeDirectory: homeDirectory).path

        commands.append(PlannedCommand(
            stage: .verify,
            description: "Проверка временного раздела \(staging.volumeName) (\(staging.deviceIdentifier)) перед очисткой",
            executable: "/usr/sbin/diskutil",
            arguments: ["info", staging.deviceIdentifier],
            requiresRoot: false,
            destructive: false
        ))
        commands.append(PlannedCommand(
            stage: .partition,
            description: "Безопасное удаление ТОЛЬКО временного раздела \(staging.volumeName) (\(staging.deviceIdentifier))",
            executable: "/usr/sbin/diskutil",
            arguments: ["eraseVolume", "free", "none", staging.deviceIdentifier],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .partition,
            description: "Расширение APFS контейнера \(staging.apfsPhysicalStore) для возврата места в macOS",
            executable: "/usr/sbin/diskutil",
            arguments: ["apfs", "resizeContainer", staging.apfsPhysicalStore, "0"],
            requiresRoot: true,
            destructive: true
        ))

        if staging.launchAgentInstalled {
            let daemonPath = StagingReclaimManager.launchDaemonPlistPath
            if FileManager.default.fileExists(atPath: daemonPath) {
                commands.append(PlannedCommand(
                    stage: .verify,
                    description: "Выгрузка LaunchDaemon \(StagingReclaimManager.launchDaemonLabel)",
                    executable: "/bin/launchctl",
                    arguments: ["bootout", "system", daemonPath],
                    requiresRoot: true,
                    destructive: false
                ))
                commands.append(PlannedCommand(
                    stage: .verify,
                    description: "Удаление файла LaunchDaemon \(StagingReclaimManager.launchDaemonLabel).plist",
                    executable: "/bin/rm",
                    arguments: ["-f", daemonPath],
                    requiresRoot: true,
                    destructive: true
                ))
            } else {
                commands.append(PlannedCommand(
                    stage: .verify,
                    description: "Выгрузка LaunchAgent \(StagingReclaimManager.launchAgentLabel)",
                    executable: "/bin/launchctl",
                    arguments: ["bootout", "gui/\(getuid())", plistPath],
                    requiresRoot: false,
                    destructive: false
                ))
                commands.append(PlannedCommand(
                    stage: .verify,
                    description: "Удаление файла LaunchAgent \(StagingReclaimManager.launchAgentLabel).plist",
                    executable: "/bin/rm",
                    arguments: ["-f", plistPath],
                    requiresRoot: false,
                    destructive: true
                ))
            }
        }

        return commands
    }

    // MARK: - Previous Aborted Install Residue Cleanup Plan & Safety Gate

    public static func validateLeftoverCleanupCommandSafety(
        _ cmd: PlannedCommand,
        residue: PreviousInstallResidue
    ) -> Bool {
        guard validateCommandSafety(cmd) else { return false }
        guard isPartitionSliceIdentifier(residue.apfsPhysicalStore) else { return false }

        let allowedSlices = Set(residue.slices.filter { slice in
            let upperName = slice.volumeName.uppercased()
            let lowerContent = slice.contentType.lowercased()
            if upperName == PartitionPlan.el2VaultVolumeName ||
                lowerContent.contains(PartitionPlan.el2VaultGptTypeGuid.lowercased()) {
                return false
            }
            return true
        }.map(\.deviceIdentifier)).filter { slice in
            guard isPartitionSliceIdentifier(slice),
                  slice != residue.apfsPhysicalStore else { return false }
            if residue.physicalDisk == "disk0",
               let num = HardwareInspector.sliceNumber(from: slice),
               num <= 3 {
                return false
            }
            return true
        }

        let exe = cmd.executable.trimmingCharacters(in: .whitespacesAndNewlines)
        switch exe {
        case "/usr/sbin/diskutil":
            guard let sub = cmd.arguments.first else { return false }
            switch sub {
            case "info":
                return cmd.arguments.count == 2 && allowedSlices.contains(cmd.arguments[1])
            case "list":
                return cmd.arguments.count == 2 && cmd.arguments[1] == residue.physicalDisk
            case "eraseVolume":
                return cmd.arguments.count == 4 &&
                    cmd.arguments[1] == "free" &&
                    cmd.arguments[2] == "none" &&
                    allowedSlices.contains(cmd.arguments[3])
            case "apfs":
                return cmd.arguments.count == 4 &&
                    cmd.arguments[1] == "resizeContainer" &&
                    cmd.arguments[2] == residue.apfsPhysicalStore &&
                    cmd.arguments[3] == "0"
            default:
                return false
            }

        case "/bin/launchctl":
            guard cmd.arguments.count == 3,
                  cmd.arguments[0] == "bootout",
                  (cmd.arguments[1].hasPrefix("gui/") || cmd.arguments[1] == "system") else {
                return false
            }
            let plistPath = normalizePath(cmd.arguments[2])
            return plistPath.hasSuffix("/\(StagingReclaimManager.launchAgentLabel).plist")

        case "/bin/rm":
            guard cmd.arguments.count == 2, cmd.arguments[0] == "-f" else { return false }
            let target = normalizePath(cmd.arguments[1])
            return target.hasSuffix("/\(StagingReclaimManager.launchAgentLabel).plist") ||
                target.hasSuffix("/\(StagingReclaimManager.reclaimScriptFileName)")

        default:
            return false
        }
    }

    public static func buildLeftoverCleanupPlan(
        residue: PreviousInstallResidue,
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser
    ) -> [PlannedCommand] {
        var commands: [PlannedCommand] = []
        let plistPath = StagingReclaimManager.launchAgentPlistURL(homeDirectory: homeDirectory).path
        let scriptPath = StagingReclaimManager.reclaimScriptURL(homeDirectory: homeDirectory).path

        for slice in residue.slices {
            commands.append(PlannedCommand(
                stage: .partition,
                description: "Удаление остаточного раздела \(slice.volumeName) (\(slice.deviceIdentifier), \(ByteFormat.gib(slice.sizeBytes)))",
                executable: "/usr/sbin/diskutil",
                arguments: ["eraseVolume", "free", "none", slice.deviceIdentifier],
                requiresRoot: true,
                destructive: true
            ))
        }

        commands.append(PlannedCommand(
            stage: .partition,
            description: "Расширение APFS контейнера \(residue.apfsPhysicalStore) для полного возврата места в macOS",
            executable: "/usr/sbin/diskutil",
            arguments: ["apfs", "resizeContainer", residue.apfsPhysicalStore, "0"],
            requiresRoot: true,
            destructive: true
        ))

        if FileManager.default.fileExists(atPath: plistPath) {
            commands.append(PlannedCommand(
                stage: .verify,
                description: "Выгрузка LaunchAgent \(StagingReclaimManager.launchAgentLabel)",
                executable: "/bin/launchctl",
                arguments: ["bootout", "gui/\(getuid())", plistPath],
                requiresRoot: false,
                destructive: false
            ))
            commands.append(PlannedCommand(
                stage: .verify,
                description: "Удаление файла LaunchAgent \(StagingReclaimManager.launchAgentLabel).plist",
                executable: "/bin/rm",
                arguments: ["-f", plistPath],
                requiresRoot: false,
                destructive: true
            ))
        }
        if FileManager.default.fileExists(atPath: scriptPath) {
            commands.append(PlannedCommand(
                stage: .verify,
                description: "Удаление скрипта \(StagingReclaimManager.reclaimScriptFileName)",
                executable: "/bin/rm",
                arguments: ["-f", scriptPath],
                requiresRoot: false,
                destructive: true
            ))
        }

        commands.append(PlannedCommand(
            stage: .verify,
            description: "Проверка восстановленной таблицы разделов на \(residue.physicalDisk)",
            executable: "/usr/sbin/diskutil",
            arguments: ["list", residue.physicalDisk],
            requiresRoot: false,
            destructive: false
        ))

        return commands
    }

    private static func containsForbiddenShellToken(_ text: String) -> Bool {
        for token in forbiddenShellTokens where text.contains(token) {
            return true
        }
        return false
    }

    private static func containsPathTraversal(_ text: String) -> Bool {
        let candidate = extractPathValue(from: text)
        if candidate == ".." || candidate.hasPrefix("../") || candidate.hasSuffix("/..") || candidate.contains("/../") {
            return true
        }
        return false
    }

    private static func extractPathValue(from arg: String) -> String {
        if arg.hasPrefix("of=") || arg.hasPrefix("if=") {
            return String(arg.dropFirst(3))
        }
        if let eqIdx = arg.firstIndex(of: "="), arg.hasPrefix("--") {
            return String(arg[arg.index(after: eqIdx)...])
        }
        return arg
    }

    private static func extractWriteTargetArguments(exeName: String, arguments: [String]) -> [String] {
        var targets: [String] = []
        switch exeName {
        case "cp", "mv", "rsync", "qemu-img", "asiwin-qcow2-raw", "wimlib-imagex":
            if let last = arguments.last {
                targets.append(last)
            }
        case "dd":
            for arg in arguments where arg.hasPrefix("of=") {
                targets.append(String(arg.dropFirst(3)))
            }
        case "rm", "diskutil", "newfs_msdos", "mkntfs", "kmutil", "chmod", "chown", "touch", "mkdir", "truncate", "tee":
            targets.append(contentsOf: arguments.filter { !$0.hasPrefix("-") })
        default:
            for (idx, arg) in arguments.enumerated() {
                if (arg == "--out" || arg == "-o" || arg == "--output"), idx + 1 < arguments.count {
                    targets.append(arguments[idx + 1])
                }
            }
        }
        return targets
    }

    private static func isProtectedPath(_ rawPath: String) -> Bool {
        let normalized = normalizePath(rawPath)
        if isProtectedExactFile(normalized) { return true }
        if isStrictlyForbiddenInMutatingCommand(normalized) { return true }
        return false
    }

    private static func isProtectedExactFile(_ rawPath: String) -> Bool {
        let normalized = normalizePath(rawPath)
        for protected in protectedExactPaths {
            if normalized == protected || normalized.hasPrefix(protected + "/") {
                return true
            }
        }
        return false
    }

    private static func isStrictlyForbiddenInMutatingCommand(_ rawPath: String) -> Bool {
        let normalized = normalizePath(rawPath)
        for prefix in protectedRootPrefixes {
            if normalized == prefix || normalized.hasPrefix(prefix + "/") {
                return true
            }
        }
        if normalized == "/Volumes/w11-dev/images/winram.img" ||
            normalized.hasSuffix("/winram.img") {
            return true
        }
        if normalized == "source" ||
            normalized.hasPrefix("source/") ||
            normalized.contains("/source/") ||
            normalized.hasSuffix("/source") {
            return true
        }
        return false
    }

    private static func normalizePath(_ raw: String) -> String {
        var cleaned = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        while cleaned.count > 1 && cleaned.hasSuffix("/") {
            cleaned.removeLast()
        }
        return cleaned
    }

    // MARK: - Preflight Safety Checks

    public static func evaluatePreflight(
        hardware: HardwareSnapshot?,
        image: WindowsImageInfo?,
        plan: PartitionPlan?,
        assets: AssetInventory?,
        options: InstallOptions,
        targetContainer: DiskContainerInfo? = nil
    ) -> [PreflightCheckResult] {
        var checks: [PreflightCheckResult] = []

        // 1. Architecture
        if let hw = hardware {
            let isArm64 = hw.architecture.lowercased() == "arm64"
            checks.append(PreflightCheckResult(
                id: "arch",
                title: "Архитектура Apple Silicon (ARM64)",
                detail: isArm64
                    ? "Обнаружен Apple Silicon (\(hw.architecture), \(hw.cpuBrand))."
                    : "Неподдерживаемая архитектура: \(hw.architecture). Требуется ARM64.",
                severity: isArm64 ? .pass : .blocker
            ))

            // 2. SoC Profile
            if hw.socProfile.supported {
                let verifiedNote = hw.socProfile.liveVerified
                    ? "Подтверждён на реальном железе (L2/L4)."
                    : "Поддерживаемый профиль (\(hw.socProfile.bootBinName)), рекомендована предварительная проверка в Dry-Run."
                checks.append(PreflightCheckResult(
                    id: "soc",
                    title: "Профиль SoC: \(hw.socProfile.marketingName) (\(hw.socProfile.socId))",
                    detail: "\(verifiedNote) Wi-Fi/BT: \(hw.socProfile.wifiChip).",
                    severity: .pass
                ))
            } else {
                checks.append(PreflightCheckResult(
                    id: "soc",
                    title: "Профиль SoC",
                    detail: "Модель \(hw.modelIdentifier) не имеет проверенного профиля загрузчика.",
                    severity: .blocker
                ))
            }

            // 3. AC Power
            if hw.onACPower {
                let pct = hw.batteryPercent.map { " (заряд \($0)%)" } ?? ""
                checks.append(PreflightCheckResult(
                    id: "power",
                    title: "Питание от сети",
                    detail: "Подключён адаптер питания\(pct).",
                    severity: .pass
                ))
            } else {
                let pct = hw.batteryPercent.map { " (\($0)%)" } ?? ""
                checks.append(PreflightCheckResult(
                    id: "power",
                    title: "Питание от батареи\(pct)",
                    detail: "Рекомендуется подключить зарядное устройство перед изменением разделов APFS.",
                    severity: .warning
                ))
            }

            // 4. FileVault
            if hw.fileVaultEnabled {
                checks.append(PreflightCheckResult(
                    id: "filevault",
                    title: "FileVault активен",
                    detail: "APFS resize поддерживается с FileVault, но операция может занять больше времени.",
                    severity: .warning
                ))
            } else {
                checks.append(PreflightCheckResult(
                    id: "filevault",
                    title: "FileVault отключён",
                    detail: "Сжатие APFS контейнера пройдёт без дополнительного шифрования.",
                    severity: .pass
                ))
            }

            // 5. Time Machine Local Snapshots
            if hw.localSnapshotsCount > 0 {
                checks.append(PreflightCheckResult(
                    id: "snapshots",
                    title: "Локальные снимки Time Machine (\(hw.localSnapshotsCount))",
                    detail: "Локальные снимки могут удерживать место в APFS. При нехватке места выполните `tmutil thinlocalsnapshots / 20000000000 4`.",
                    severity: .warning
                ))
            } else {
                checks.append(PreflightCheckResult(
                    id: "snapshots",
                    title: "Локальные снимки Time Machine",
                    detail: "Локальных снимков не обнаружено — свободное место APFS доступно сразу.",
                    severity: .pass
                ))
            }

            // 5b. macOS 26+ (Tahoe/27+) Hollow APFS Stub Safety Gate
            let stubSafety = StubOSManager.evaluateMacOSStubSafety(
                macOSVersion: hw.macOSVersion,
                confirmRealVolumeGroup: options.confirmRealMacOSVolumeGroup
            )
            if stubSafety.isTahoeOrNewer {
                if options.confirmRealMacOSVolumeGroup {
                    checks.append(PreflightCheckResult(
                        id: "macos_stub_policy",
                        title: "macOS \(stubSafety.macOSVersion): режим реального 2-го тома macOS",
                        detail: "Пустой (hollow) APFS-стаб отключён; используются только ASIBOOT0 и setup_1tr.sh поверх подтверждённой реальной 2-й группы томов macOS.",
                        severity: .pass
                    ))
                } else {
                    checks.append(PreflightCheckResult(
                        id: "macos_stub_policy",
                        title: "macOS \(stubSafety.macOSVersion): пустой APFS-стаб запрещён",
                        detail: stubSafety.guidance,
                        severity: options.mode == .live ? .blocker : .warning
                    ))
                }
            }
        } else {
            checks.append(PreflightCheckResult(
                id: "hardware_missing",
                title: "Сканирование оборудования",
                detail: "Данные о системе ещё не получены. Нажмите «Обновить».",
                severity: .blocker
            ))
        }

        // 6. APFS Free Space Floor (25 GiB hard safety reserve after ASIWIN_TMP + WINESP 512 MiB + ASIWIN_EL2_VAULT 64 MiB + WIN11 + AsiWin APFS Stub)
        let activeContainer = targetContainer ?? hardware?.primaryContainer
        let expectedStubMinBytes = PartitionPlan.recommendedStubOsBytes(forMacOSVersion: hardware?.macOSVersion)
        if let plan = plan {
            let reserveOK = plan.macOSRemainingFreeBytes >= PartitionPlan.minMacOSFreeReserveBytes
            let winSizeOK = plan.win11Bytes >= PartitionPlan.minWindowsSizeBytes
            let stagingOK = plan.stagingBytes >= PartitionPlan.minStagingBytes
            let stubOK = plan.stubOsBytes >= PartitionPlan.defaultStubOsBytes
            let qcowVirtualBytes = readQcow2VirtualSizeBytes(for: image)
            // Account for GPT + APFS partition alignment (~4-16 MiB) by requiring >= 128 MiB headroom above virtual size
            let fitsQcow2 = qcowVirtualBytes.map { plan.win11Bytes >= $0 + 128 * mibBytes } ?? true
            let espMiB = Int(plan.winEspBytes / mibBytes)
            let vaultNote = plan.el2VaultBytes > 0 ? " + \(plan.el2VaultVolumeName) \(Int(plan.el2VaultBytes / mibBytes)) МБ" : ""
            if reserveOK && winSizeOK && stagingOK && stubOK && fitsQcow2 {
                checks.append(PreflightCheckResult(
                    id: "disk_space",
                    title: "Резерв свободного места macOS (>= 25 ГБ)",
                    detail: "Том \(plan.targetVolumeName): \(plan.stagingVolumeName) \(ByteFormat.gib(plan.stagingBytes)) (ExFAT, временный) + WINESP \(espMiB) МБ (EFI)\(vaultNote) + WIN11 \(ByteFormat.gib(plan.win11Bytes)) (4Kn NTFS) + \(plan.stubOsVolumeName) \(ByteFormat.gib(plan.stubOsBytes)) (APFS Stub). Остаток macOS: \(ByteFormat.gib(plan.macOSRemainingFreeBytes)) (после авто-возврата: \(ByteFormat.gib(plan.macOSFreeAfterReclaimBytes))).",
                    severity: .pass
                ))
            } else if !fitsQcow2, let neededBytes = qcowVirtualBytes {
                let minGiB = Int(ceil(Double(neededBytes + 128 * mibBytes) / Double(gibBytes)))
                checks.append(PreflightCheckResult(
                    id: "disk_space",
                    title: "Раздел WIN11 меньше виртуального размера QCOW2",
                    detail: "Выбран раздел WIN11 \(ByteFormat.gib(plan.win11Bytes)), а виртуальный размер образа \(image?.fileName ?? "QCOW2") составляет \(ByteFormat.gib(neededBytes)). Увеличьте размер WIN11 минимум до \(minGiB) ГБ.",
                    severity: options.mode == .live ? .blocker : .warning
                ))
            } else {
                checks.append(PreflightCheckResult(
                    id: "disk_space",
                    title: "Нарушен безопасный резерв macOS",
                    detail: "Остаток свободного места macOS (\(ByteFormat.gib(plan.macOSRemainingFreeBytes))) ниже обязательного порога 25.0 ГБ с учётом ASIWIN_TMP + WINESP + ASIWIN_EL2_VAULT + WIN11 + AsiWin Stub.",
                    severity: .blocker
                ))
            }
        } else {
            let stagingNeeded = computeStagingPartitionBytes(for: image, assets: assets)
            let vaultNeeded = options.provisionEl2Vault ? PartitionPlan.defaultEl2VaultBytes : 0
            let minCarveBytes = PartitionPlan.minWindowsSizeBytes + PartitionPlan.defaultWinEspBytes + vaultNeeded + stagingNeeded + expectedStubMinBytes
            let minNeededBytes = minCarveBytes + PartitionPlan.minMacOSFreeReserveBytes
            if let cont = activeContainer,
               let physShrink = cont.physicalShrinkableBytes,
               cont.effectiveFreeBytesAfterCleanup >= minNeededBytes,
               physShrink < minCarveBytes {
                checks.append(PreflightCheckResult(
                    id: "disk_space",
                    title: "APFS ограничивает сжатие тома (снимки Time Machine / кэш)",
                    detail: "Логически свободно \(ByteFormat.gib(cont.effectiveFreeBytesAfterCleanup)), но ядро APFS сейчас позволяет сжать \(cont.apfsPhysicalStore) только на \(ByteFormat.gib(physShrink)) (нужно минимум \(ByteFormat.gib(minCarveBytes))). Освободите снимки в Терминале: `tmutil thinlocalsnapshots / 50000000000 4` и перезапустите проверку.",
                    severity: .blocker
                ))
            } else {
                let freeText = activeContainer.map { ByteFormat.gib($0.effectiveFreeBytesAfterCleanup) } ?? "неизвестно"
                checks.append(PreflightCheckResult(
                    id: "disk_space",
                    title: "Недостаточно свободного места в APFS",
                    detail: "Свободно: \(freeText). Для безопасной установки нужно минимум \(ByteFormat.gib(minNeededBytes)) (40 ГБ WIN11 + 512 МБ WINESP + 64 МБ Vault + \(ByteFormat.gib(stagingNeeded)) ASIWIN_TMP + \(ByteFormat.gib(expectedStubMinBytes)) AsiWin Stub + 25 ГБ резерв macOS).",
                    severity: .blocker
                ))
            }
        }

        // 7. Windows Image Verification
        if let img = image {
            if img.kind == .unknown {
                checks.append(PreflightCheckResult(
                    id: "image",
                    title: "Формат образа Windows",
                    detail: "Файл \(img.fileName) не распознан по сигнатуре (\(img.magicSummary)).",
                    severity: .blocker
                ))
            } else if !img.isARM64Verified {
                checks.append(PreflightCheckResult(
                    id: "image",
                    title: "Архитектура образа Windows",
                    detail: "Образ \(img.fileName) не подтверждён как Windows 11 ARM64. Установка x64-образа на Apple Silicon невозможна.",
                    severity: .blocker
                ))
            } else {
                checks.append(PreflightCheckResult(
                    id: "image",
                    title: "Образ Windows 11 ARM64 подтверждён",
                    detail: "\(img.fileName) (\(img.kind.displayBadge), \(ByteFormat.human(img.fileSizeBytes)), \(img.magicSummary)).",
                    severity: .pass
                ))
            }
        } else {
            checks.append(PreflightCheckResult(
                id: "image",
                title: "Образ Windows 11 не выбран",
                detail: "Выберите локальный файл .iso, .wim, .qcow2 или .img Windows 11 ARM64.",
                severity: .blocker
            ))
        }

        // 8. ASIBOOT0 & Signed Drivers (all 10 signed ARM64 WDK bundles incl. AppleBt, AppleMedia+MFT, AppleAne + optional AppleAgxWddm & Borealis UMDs)
        let expectedDrivers = AssetInventory.expectedSignedDriverCount
        if let assets = assets {
            if assets.bootBinValid && assets.hasCompleteDriverSet {
                var extras: [String] = []
                if assets.appleBtBundlePresent {
                    extras.append("AppleBt.sys/AppleBt.inf")
                } else if assets.appleBtInfPresent {
                    extras.append("AppleBt.inf")
                }
                if assets.appleMediaMftPresent {
                    extras.append("AppleMediaMft.dll")
                }
                if assets.appleAneBundlePresent {
                    extras.append("AppleAne")
                }
                let extraNote = extras.isEmpty ? "" : " (\(max(assets.signedInfCount, expectedDrivers)) INF, вкл. \(extras.joined(separator: ", ")))"
                let wddmNote = assets.appleAgxWddmPresent ? " + AppleAgxWddm" : ""
                let vkNote: String
                if assets.borealisVulkanIcdPresent {
                    vkNote = " + Borealis UMDs (vulkan_asahi.dll / asahi_d3dkmt_icd.json)"
                } else if assets.vulkanIcdPresent {
                    vkNote = " + Vulkan ICD (AppleAgxVkIcd.dll)"
                } else {
                    vkNote = ""
                }
                let fwNote = assets.firmwarePackValid ? " + \(assets.firmwarePackSummary)" : ""
                let strayNote = assets.strayAppleBtInfInWlanBt ? " (Обнаружен лишний AppleBt.inf в AppleWlanBt/ — будет пропущен в Phase-2)" : ""
                checks.append(PreflightCheckResult(
                    id: "boot_assets",
                    title: "Загрузчик ASIBOOT0 и драйверы готовы",
                    detail: "\(assets.bootBinSummary). Подписанных драйверов: \(assets.signedDriverCount)/\(expectedDrivers)\(extraNote)\(wddmNote)\(vkNote)\(fwNote).\(strayNote)",
                    severity: assets.strayAppleBtInfInWlanBt ? .warning : .pass
                ))
            } else if !assets.bootBinValid {
                checks.append(PreflightCheckResult(
                    id: "boot_assets",
                    title: "Отсутствует валидный ASIBOOT0 boot.bin",
                    detail: assets.bootBinSummary,
                    severity: options.mode == .live ? .blocker : .warning
                ))
            } else {
                let missing = assets.missingExpectedDriverBundles
                let missingNote = missing.isEmpty ? "" : " Отсутствуют: \(missing.joined(separator: ", "))."
                checks.append(PreflightCheckResult(
                    id: "boot_assets",
                    title: "Неполный набор подписанных драйверов (\(assets.signedDriverCount)/\(expectedDrivers))",
                    detail: "\(assets.bootBinSummary). Рекомендуется полный комплект из \(expectedDrivers) WDK-драйверов.\(missingNote)",
                    severity: .warning
                ))
            }
        } else {
            checks.append(PreflightCheckResult(
                id: "boot_assets",
                title: "Ассеты загрузчика и драйверов",
                detail: "Инвентаризация ассетов ещё не завершена.",
                severity: options.mode == .live ? .blocker : .warning
            ))
        }

        // 9. Required CLI Tools
        if let hw = hardware, let img = image {
            switch img.kind {
            case .iso, .wim, .esd:
                // Two-Stage Native deployment stages ISO/WIM/ESD on ExFAT ASIWIN_TMP using built-in macOS tools
                // and applies it natively inside Phase-2 WinPE via DISM onto 4Kn NTFS (ZERO FAT32 copy, ZERO Homebrew required!).
                checks.append(PreflightCheckResult(
                    id: "tools",
                    title: "Двухэтапное нативное развёртывание (\(img.kind.rawValue) → ExFAT + Phase-2 WinPE DISM)",
                    detail: "Используются встроенные утилиты macOS (`diskutil`, `hdiutil`, `cp`, `newfs_msdos`); форматирование 4Kn NTFS и `dism /Apply-Image` выполняются автоматически в Phase-2 WinPE без Homebrew.",
                    severity: .pass
                ))
            case .qcow2:
                if let path = hw.qemuImgPath {
                    let isEmbedded = URL(fileURLWithPath: path).lastPathComponent.lowercased() == "asiwin-qcow2-raw"
                    checks.append(PreflightCheckResult(
                        id: "tools",
                        title: isEmbedded ? "Встроенный конвертер QCOW2→RAW готов" : "Конвертер QCOW2→RAW готов (qemu-img)",
                        detail: isEmbedded
                            ? "Автоматически встроен в AsiWin Installer (без Homebrew/QEMU): \(path)"
                            : path,
                        severity: .pass
                    ))
                } else {
                    checks.append(PreflightCheckResult(
                        id: "tools",
                        title: "Отсутствует встроенный конвертер QCOW2",
                        detail: "В бандле AsiWin Installer не найден asiwin-qcow2-raw. Пересоберите приложение через installer/scripts/build_dmg.sh.",
                        severity: options.mode == .live ? .blocker : .warning
                    ))
                }
            case .rawImg, .unknown:
                checks.append(PreflightCheckResult(
                    id: "tools",
                    title: "Инструменты развёртывания",
                    detail: "Используются встроенные системные утилиты macOS (`diskutil`, `dd`).",
                    severity: .pass
                ))
            }
        }

        // 10. Boot Security / Performance Profile & Unified EL2 Flags
        let socIdLower = hardware?.socProfile.socId.lowercased() ?? ""
        let isM4OrNewer = ["t8132", "t6040", "t6041"].contains(socIdLower) || socIdLower.hasPrefix("t814") || socIdLower.hasPrefix("t605")
        let vsmType = options.bootProfile.bcdVsmLaunchType(whqlSigned: options.whqlSigned)
        if options.bootProfile == .securityDevNV2 && !socIdLower.isEmpty && !isM4OrNewer {
            checks.append(PreflightCheckResult(
                id: "boot_profile",
                title: "Профиль \(options.bootProfile.shortTitle) требует Apple M4+",
                detail: "Обнаружен SoC \(socIdLower): аппаратный FEAT_NV2 доступен на Apple M4+. Рекомендуется профиль Gaming / Thin-EL2 W^X. Флаги: \(options.resolvedWinFlagsHex).",
                severity: .warning
            ))
        } else {
            let vsmNote = (options.bootProfile == .securityDevNV2 && !options.whqlSigned)
                ? " VSM=off (Tier-B test-signed защита от 0x7B на AppleAns.sys) + резервная запись BCD {asiwin-thin-el2}."
                : " hypervisor=\(options.bootProfile.bcdHypervisorLaunchType), vsm=\(vsmType)."
            checks.append(PreflightCheckResult(
                id: "boot_profile",
                title: "Профиль загрузки: \(options.bootProfile.shortTitle)",
                detail: "WIN_FLAGS=\(options.resolvedWinFlagsHex).\(vsmNote)",
                severity: .pass
            ))
        }

        // 11. Upfront Windows Account & NetBIOS Computer Name Validation
        let accountErrors = WindowsAccountValidator.validate(options.windowsSetupConfig)
        if accountErrors.isEmpty {
            let cfg = options.windowsSetupConfig
            let pwdNote = cfg.hasPasswordConfigured ? "с паролем (UTF-16LE Base64)" : "без пароля"
            checks.append(PreflightCheckResult(
                id: "windows_account",
                title: "Учётная запись Windows: \(cfg.username) @ \(cfg.computerName)",
                detail: "Вход \(pwdNote), локаль \(cfg.locale), раскладки \(cfg.keyboardLayouts.map(\.shortCode).joined(separator: "+")), BitLocker: \(cfg.bitLockerPolicy.rawValue).",
                severity: .pass
            ))
        } else {
            checks.append(PreflightCheckResult(
                id: "windows_account",
                title: "Некорректные параметры учётной записи Windows (\(accountErrors.count))",
                detail: accountErrors.map(\.message).joined(separator: " "),
                severity: .blocker
            ))
        }

        // 12. Execution Mode Status
        switch options.mode {
        case .dryRun:
            checks.append(PreflightCheckResult(
                id: "exec_mode",
                title: "Режим Dry-Run (без изменения диска)",
                detail: "Все 6 этапов будут проверены и залогированы без записи на SSD и без изменения разделов macOS. EL2: \(options.resolvedWinFlagsHex).",
                severity: .pass
            ))
        case .live:
            checks.append(PreflightCheckResult(
                id: "exec_mode",
                title: "Боевой режим (Live)",
                detail: "Внимание: будут запрошены права администратора, сжат контейнер APFS и созданы разделы ASIWIN_TMP (временный), WINESP (512 МБ), ASIWIN_EL2_VAULT (64 МБ) и WIN11. EL2: \(options.resolvedWinFlagsHex).",
                severity: .warning
            ))
        }

        return checks
    }

    // MARK: - Transparent Execution Plan Builder

    public static func buildExecutionPlan(
        hardware: HardwareSnapshot?,
        image: WindowsImageInfo?,
        plan: PartitionPlan?,
        assets: AssetInventory?,
        options: InstallOptions,
        targetContainer: DiskContainerInfo? = nil,
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser,
        stagingMetaDirectory: String = "/tmp/asiwin-stage-meta"
    ) -> [PlannedCommand] {
        var commands: [PlannedCommand] = []

        let activeContainer = targetContainer ?? hardware?.primaryContainer
        let physicalDisk = activeContainer?.physicalDisk ?? HardwareInspector.baseWholeDisk(from: plan?.apfsPhysicalStore ?? "disk0s2")
        let apfsStore = plan?.apfsPhysicalStore ?? activeContainer?.apfsPhysicalStore ?? "disk0s2"
        let targetMacOSBytes = plan?.targetMacOSContainerBytes ?? 0
        let win11GiB = plan.map { Int($0.win11Bytes / gibBytes) } ?? Int(options.windowsSizeGiB)
        let stagingBytes = plan?.stagingBytes ?? computeStagingPartitionBytes(for: image, assets: assets)
        let stagingGiB = max(4, Int(stagingBytes / gibBytes))
        let stagingVolName = plan?.stagingVolumeName ?? PartitionPlan.stagingVolumeName
        let stagingFormat = plan?.stagingFormat ?? PartitionPlan.defaultStagingFormat
        let bootBinName = hardware?.socProfile.bootBinName ?? StubOSManager.bootBinName(forSocId: hardware?.socProfile.socId)
        let bootBinPath = assets?.bootBinPath ?? "/Volumes/w11-dev/images/\(bootBinName)"
        let hollowStubBlocked = StubOSManager.isHollowStubBlocked(macOSVersion: hardware?.macOSVersion ?? "15.2")

        // Stage 1: Preflight (read-only)
        commands.append(PlannedCommand(
            stage: .preflight,
            description: "Снимок текущего состояния APFS контейнера",
            executable: "/usr/sbin/diskutil",
            arguments: ["apfs", "list"],
            requiresRoot: false,
            destructive: false
        ))
        commands.append(PlannedCommand(
            stage: .preflight,
            description: "Проверка таблицы разделов GPT на \(physicalDisk)",
            executable: "/usr/sbin/diskutil",
            arguments: ["list", physicalDisk],
            requiresRoot: false,
            destructive: false
        ))

        let winEspBytes = plan?.winEspBytes ?? PartitionPlan.defaultWinEspBytes
        let el2VaultBytes = plan?.el2VaultBytes ?? (options.provisionEl2Vault ? PartitionPlan.defaultEl2VaultBytes : 0)
        let win11Bytes = plan?.win11Bytes ?? (UInt64(max(40, win11GiB)) * gibBytes)
        let stubVolName = plan?.stubOsVolumeName ?? PartitionPlan.stubOsVolumeName
        let stubFormat = plan?.stubOsFormat ?? PartitionPlan.stubOsFormat
        let stubBytes = plan?.stubOsBytes ?? PartitionPlan.recommendedStubOsBytes(forMacOSVersion: hardware?.macOSVersion)
        let winEspMiB = Int(winEspBytes / mibBytes)
        let vaultMiB = Int(el2VaultBytes / mibBytes)

        // Stage 2: Two-Stage Native GPT Partitioning (Dynamic slice resolution — ZERO hardcoded /dev/rdisk0s5!)
        // Preserves disk0s1 (Apple_APFS_ISC), disk0s2 (Macintosh HD, >= 25 GiB free), and disk0s3 (Recovery).
        // Exact reclaim-friendly order:
        //   1. ASIWIN_TMP       (ExFAT, 8–12 GiB — immediately after Macintosh HD for seamless APFS reclaim!)
        //   2. WINESP           (FAT32, 512 MiB, GPT type C12A7328-F81F-11D2-BA4B-00A0C93EC93B EFI System Partition)
        //   3. ASIWIN_EL2_VAULT (raw %noformat%, 64 MiB, GPT type A51E1200-BA07-4F7D-8C2A-E127A0170001 — fTPM/NVRAM sealed vault)
        //   4. WIN11            (Microsoft Basic Data, 40 GiB..1.8 TiB — formatted to native 4Kn NTFS /A:4096 in Phase-2 WinPE by exact GPT GUID!)
        //   5. AsiWin           (Apple_APFS, 2.5 GiB on macOS <= 15; macOS 26+ skips hollow stub and stages RecoveryApp + Mach-O CTXR!)
        if let residue = activeContainer?.residue, residue.hasResidue {
            for slice in residue.slices {
                if slice.volumeName.uppercased() == PartitionPlan.el2VaultVolumeName ||
                    slice.contentType.lowercased().contains(PartitionPlan.el2VaultGptTypeGuid.lowercased()) {
                    continue
                }
                commands.append(PlannedCommand(
                    stage: .partition,
                    description: "Авто-очистка остаточного раздела прошлой установки \(slice.volumeName) (\(slice.deviceIdentifier))",
                    executable: "/usr/sbin/diskutil",
                    arguments: ["eraseVolume", "free", "none", slice.deviceIdentifier],
                    requiresRoot: true,
                    destructive: true
                ))
            }
            commands.append(PlannedCommand(
                stage: .partition,
                description: "Возврат освобождённого места в APFS контейнер \(apfsStore) перед чистой разметкой",
                executable: "/usr/sbin/diskutil",
                arguments: ["apfs", "resizeContainer", apfsStore, "0"],
                requiresRoot: true,
                destructive: true
            ))
        }

        commands.append(PlannedCommand(
            stage: .partition,
            description: "Безопасное сжатие APFS контейнера \(apfsStore) с сохранением резерва >= 25 ГБ",
            executable: "/usr/sbin/diskutil",
            arguments: ["apfs", "resizeContainer", apfsStore, "\(targetMacOSBytes)"],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .partition,
            description: "Создание временного staging-раздела \(stagingVolName) (\(stagingGiB) ГБ, \(stagingFormat)) сразу после \(plan?.targetVolumeName ?? "Macintosh HD")",
            executable: "/usr/sbin/diskutil",
            arguments: ["addPartition", apfsStore, stagingFormat, stagingVolName, "\(stagingBytes)B"],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .partition,
            description: "Создание системного EFI-раздела WINESP (\(winEspMiB) МБ, GPT EFI \(PartitionPlan.winEspGptTypeGuid))",
            executable: "/usr/sbin/diskutil",
            arguments: ["addPartition", dynamicTmpSliceToken, "%\(PartitionPlan.winEspGptTypeGuid)%", "%noformat%", "\(winEspBytes)B"],
            requiresRoot: true,
            destructive: true
        ))
        let win11AnchorToken: String
        if options.provisionEl2Vault && el2VaultBytes > 0 {
            commands.append(PlannedCommand(
                stage: .partition,
                description: "Создание изолированного раздела \(PartitionPlan.el2VaultVolumeName) (\(vaultMiB) МБ, GPT \(PartitionPlan.el2VaultGptTypeGuid), %noformat%)",
                executable: "/usr/sbin/diskutil",
                arguments: ["addPartition", dynamicWinEspSliceToken, "%\(PartitionPlan.el2VaultGptTypeGuid)%", "%noformat%", "\(el2VaultBytes)B"],
                requiresRoot: true,
                destructive: true
            ))
            win11AnchorToken = dynamicEl2VaultSliceToken
        } else {
            win11AnchorToken = dynamicWinEspSliceToken
        }
        commands.append(PlannedCommand(
            stage: .partition,
            description: "Создание раздела WIN11 (\(win11GiB) ГБ, Microsoft Basic Data — нативный 4Kn NTFS /A:4096 в Phase-2 WinPE по GPT GUID)",
            executable: "/usr/sbin/diskutil",
            arguments: ["addPartition", win11AnchorToken, "ExFAT", "WIN11", "\(win11Bytes)B"],
            requiresRoot: true,
            destructive: true
        ))
        if !hollowStubBlocked {
            commands.append(PlannedCommand(
                stage: .partition,
                description: "Создание APFS Stub OS контейнера \(stubVolName) (\(ByteFormat.gib(stubBytes)), \(stubFormat)) для Apple 1TR kmutil",
                executable: "/usr/sbin/diskutil",
                arguments: ["addPartition", dynamicWin11SliceToken, stubFormat, stubVolName, "0"],
                requiresRoot: true,
                destructive: true
            ))
        }

        // Stage 3: Stage / Deploy Windows 11 ARM64 Image
        // NEVER copy a >4 GiB install.wim/install.esd onto FAT32! Stage ISO/WIM/ESD cleanly onto ExFAT ASIWIN_TMP.
        // ISO file lookups (bootaa64.efi / boot.sdi / BCD / boot.wim / install.{wim,esd}) run case-insensitively in InstallPipeline!
        if let img = image {
            switch img.kind {
            case .iso:
                commands.append(PlannedCommand(
                    stage: .deployImage,
                    description: "Монтирование ISO-образа Windows 11 ARM64 (только чтение)",
                    executable: "/usr/bin/hdiutil",
                    arguments: ["attach", "-readonly", "-nobrowse", "-mountpoint", "/Volumes/ASIWIN_ISO", img.path],
                    requiresRoot: false,
                    destructive: false
                ))
                commands.append(PlannedCommand(
                    stage: .deployImage,
                    description: "Подготовка каталогов sources и WinPE на ExFAT \(stagingVolName)",
                    executable: "/bin/mkdir",
                    arguments: ["-p", "/Volumes/\(stagingVolName)/AsiWinStaging/sources", "/Volumes/\(stagingVolName)/AsiWinStaging/WinPE"],
                    requiresRoot: true,
                    destructive: true
                ))
                commands.append(PlannedCommand(
                    stage: .deployImage,
                    description: "Подготовка каталогов Phase-2 WinPE (Boot, BCD, boot.sdi, sources) на WINESP",
                    executable: "/bin/mkdir",
                    arguments: ["-p", "/Volumes/WINESP/EFI/Boot", "/Volumes/WINESP/EFI/Microsoft/Boot", "/Volumes/WINESP/boot", "/Volumes/WINESP/sources"],
                    requiresRoot: true,
                    destructive: true
                ))
                commands.append(PlannedCommand(
                    stage: .deployImage,
                    description: "Размонтирование ISO-образа после регистронезависимого копирования WinPE/sources",
                    executable: "/usr/bin/hdiutil",
                    arguments: ["detach", "/Volumes/ASIWIN_ISO"],
                    requiresRoot: false,
                    destructive: false
                ))
            case .wim:
                commands.append(PlannedCommand(
                    stage: .deployImage,
                    description: "Подготовка каталога sources на ExFAT staging-разделе \(stagingVolName)",
                    executable: "/bin/mkdir",
                    arguments: ["-p", "/Volumes/\(stagingVolName)/AsiWinStaging/sources"],
                    requiresRoot: true,
                    destructive: true
                ))
                commands.append(PlannedCommand(
                    stage: .deployImage,
                    description: "Копирование install.wim (редакция #\(options.selectedWimIndex)) на ExFAT \(stagingVolName) для Phase-2 WinPE DISM",
                    executable: "/bin/cp",
                    arguments: [img.path, "/Volumes/\(stagingVolName)/AsiWinStaging/sources/install.wim"],
                    requiresRoot: true,
                    destructive: true
                ))
            case .esd:
                commands.append(PlannedCommand(
                    stage: .deployImage,
                    description: "Подготовка каталога sources на ExFAT staging-разделе \(stagingVolName)",
                    executable: "/bin/mkdir",
                    arguments: ["-p", "/Volumes/\(stagingVolName)/AsiWinStaging/sources"],
                    requiresRoot: true,
                    destructive: true
                ))
                commands.append(PlannedCommand(
                    stage: .deployImage,
                    description: "Копирование install.esd (редакция #\(options.selectedWimIndex)) на ExFAT \(stagingVolName) для Phase-2 WinPE DISM",
                    executable: "/bin/cp",
                    arguments: [img.path, "/Volumes/\(stagingVolName)/AsiWinStaging/sources/install.esd"],
                    requiresRoot: true,
                    destructive: true
                ))
            case .qcow2:
                let converter = hardware?.qemuImgPath ?? HardwareInspector.locateQcow2Converter() ?? "/opt/homebrew/bin/qemu-img"
                let isEmbedded = URL(fileURLWithPath: converter).lastPathComponent.lowercased() == "asiwin-qcow2-raw"
                // Embedded asiwin-qcow2-raw dynamically resolves the exact WIN11 slice via statfs;
                // fallback qemu-img uses dynamic slice token resolved at runtime (ZERO hardcoded /dev/rdisk0s5!).
                let targetArg = isEmbedded ? "/Volumes/WIN11" : dynamicWin11RawDeviceToken
                commands.append(PlannedCommand(
                    stage: .deployImage,
                    description: isEmbedded
                        ? "Развёртывание QCOW2 образа на раздел WIN11 (встроенный asiwin-qcow2-raw)"
                        : "Развёртывание предустановленного QCOW2 образа на раздел WIN11",
                    executable: converter,
                    arguments: ["convert", "-p", "-f", "qcow2", "-O", "raw", img.path, targetArg],
                    requiresRoot: true,
                    destructive: true
                ))
            case .rawImg, .unknown:
                commands.append(PlannedCommand(
                    stage: .deployImage,
                    description: "Поблочная запись RAW-образа Windows 11 на динамически определённый раздел WIN11",
                    executable: "/bin/dd",
                    arguments: ["if=\(img.path)", "of=\(dynamicWin11RawDeviceToken)", "bs=4m"],
                    requiresRoot: true,
                    destructive: true
                ))
            }
        }

        // Stage 4: Drivers, Local vendorfw, Vulkan ICD, Boot Guard & Phase-2 WinPE Deploy Scripts on ExFAT ASIWIN_TMP
        // Never writes into /Volumes/WIN11 from macOS: WIN11 is formatted to native 4Kn NTFS (/A:4096) in Phase-2 WinPE.
        commands.append(PlannedCommand(
            stage: .injectDrivers,
            description: "Подготовка каталога staging на временном ExFAT-разделе \(stagingVolName)",
            executable: "/bin/mkdir",
            arguments: ["-p", "/Volumes/\(stagingVolName)/AsiWinStaging"],
            requiresRoot: true,
            destructive: true
        ))

        if options.extractMacFirmware {
            // Prefer locally extracted host vendorfw (zero redistributed Apple blobs); fall back to validated pack if provided.
            if let fwPackDir = assets?.firmwarePackDir, assets?.firmwarePackValid == true {
                commands.append(PlannedCommand(
                    stage: .injectDrivers,
                    description: "Копирование пакета прошивок firmware-pack в staging-раздел \(stagingVolName)",
                    executable: "/bin/cp",
                    arguments: ["-R", fwPackDir, "/Volumes/\(stagingVolName)/AsiWinStaging/Firmware"],
                    requiresRoot: true,
                    destructive: true
                ))
            } else {
                commands.append(PlannedCommand(
                    stage: .injectDrivers,
                    description: "Копирование локально извлечённых прошивок host Mac (vendorfw) на ExFAT \(stagingVolName)",
                    executable: "/bin/cp",
                    arguments: ["-R", "\(stagingMetaDirectory)/vendorfw", "/Volumes/\(stagingVolName)/AsiWinStaging/Firmware"],
                    requiresRoot: true,
                    destructive: true
                ))
            }
        }

        if options.injectSignedDrivers, let driversDir = assets?.signedDriversDir {
            commands.append(PlannedCommand(
                stage: .injectDrivers,
                description: "Копирование \(assets?.signedDriverCount ?? AssetInventory.expectedSignedDriverCount) подписанных драйверов Apple Silicon (WDK) в \(stagingVolName)",
                executable: "/bin/cp",
                arguments: ["-R", driversDir, "/Volumes/\(stagingVolName)/AsiWinStaging/Drivers"],
                requiresRoot: true,
                destructive: true
            ))
        }

        if options.injectSignedDrivers,
           let wddmDir = assets?.appleAgxWddmDir,
           assets?.appleAgxWddmPresent == true {
            let driversPrefix = (assets?.signedDriversDir ?? "").isEmpty ? "" : "\(assets!.signedDriversDir!)/"
            if driversPrefix.isEmpty || !wddmDir.hasPrefix(driversPrefix) {
                commands.append(PlannedCommand(
                    stage: .injectDrivers,
                    description: "Копирование WDDM 3D драйвера AppleAgxWddm в staging-раздел \(stagingVolName)",
                    executable: "/bin/cp",
                    arguments: ["-R", wddmDir, "/Volumes/\(stagingVolName)/AsiWinStaging/AppleAgxWddm"],
                    requiresRoot: true,
                    destructive: true
                ))
            }
        }

        if options.injectVulkanICD, let borealisDir = assets?.borealisUmdDir {
            commands.append(PlannedCommand(
                stage: .injectDrivers,
                description: "Копирование Borealis UMDs (AuroraD3D11Triton / AuroraD3D12 / vulkan_asahi / DXVK / asahi_d3dkmt_icd.json) в \(stagingVolName)",
                executable: "/bin/cp",
                arguments: ["-R", borealisDir, "/Volumes/\(stagingVolName)/AsiWinStaging/BorealisUMD"],
                requiresRoot: true,
                destructive: true
            ))
        }

        // Strictly guard legacy AppleAgxVk copy on `assets.vulkanIcdPresent == true`
        // (M4 Borealis bundles ship `BorealisUMD/vulkan_asahi.dll` without `wdk-signed/AppleAgxVk/`!).
        if options.injectVulkanICD, assets?.vulkanIcdPresent == true, let driversDir = assets?.signedDriversDir {
            let vkDir = URL(fileURLWithPath: driversDir).appendingPathComponent("AppleAgxVk").path
            commands.append(PlannedCommand(
                stage: .injectDrivers,
                description: "Копирование Vulkan ICD (AppleAgxVkIcd.dll) в staging-раздел \(stagingVolName)",
                executable: "/bin/cp",
                arguments: ["-R", vkDir, "/Volumes/\(stagingVolName)/AsiWinStaging/VulkanICD"],
                requiresRoot: true,
                destructive: true
            ))
        }

        if options.installBootGuard, let guardScript = assets?.bootGuardScriptPath {
            commands.append(PlannedCommand(
                stage: .injectDrivers,
                description: "Копирование скрипта защиты Windows Update Boot Guard (harden_windows_update.ps1) в \(stagingVolName)",
                executable: "/bin/cp",
                arguments: [guardScript, "/Volumes/\(stagingVolName)/AsiWinStaging/harden_windows_update.ps1"],
                requiresRoot: true,
                destructive: true
            ))
        }

        if let diagPath = assets?.asiwinDiagPath {
            commands.append(PlannedCommand(
                stage: .injectDrivers,
                description: "Подготовка каталога утилит Tools в staging-разделе \(stagingVolName)",
                executable: "/bin/mkdir",
                arguments: ["-p", "/Volumes/\(stagingVolName)/AsiWinStaging/Tools"],
                requiresRoot: true,
                destructive: true
            ))
            commands.append(PlannedCommand(
                stage: .injectDrivers,
                description: "Копирование утилиты диагностики asiwin_diag.exe в \(stagingVolName)",
                executable: "/bin/cp",
                arguments: [diagPath, "/Volumes/\(stagingVolName)/AsiWinStaging/Tools/asiwin_diag.exe"],
                requiresRoot: true,
                destructive: true
            ))
        }

        // Copy ASIWIN_DEPLOY.json + Phase-2 WinPE deploy script + Unattend.xml + startnet.cmd onto ExFAT ASIWIN_TMP
        commands.append(PlannedCommand(
            stage: .injectDrivers,
            description: "Запись манифеста Phase-2 (\(Phase2DeployGenerator.deployManifestFileName) с GPT GUID) на \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(Phase2DeployGenerator.deployManifestFileName)",
                "/Volumes/\(stagingVolName)/\(Phase2DeployGenerator.deployManifestFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .injectDrivers,
            description: "Копирование скрипта Phase-2 WinPE (\(Phase2DeployGenerator.phase2ScriptFileName)) на \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(Phase2DeployGenerator.phase2ScriptFileName)",
                "/Volumes/\(stagingVolName)/AsiWinStaging/\(Phase2DeployGenerator.phase2ScriptFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .injectDrivers,
            description: "Копирование pure-WinPE скрипта Phase-2 (\(Phase2DeployGenerator.phase2CmdScriptFileName)) в AsiWinStaging на \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(Phase2DeployGenerator.phase2CmdScriptFileName)",
                "/Volumes/\(stagingVolName)/AsiWinStaging/\(Phase2DeployGenerator.phase2CmdScriptFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .injectDrivers,
            description: "Копирование pure-WinPE скрипта Phase-2 (\(Phase2DeployGenerator.phase2CmdScriptFileName)) в корень \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(Phase2DeployGenerator.phase2CmdScriptFileName)",
                "/Volumes/\(stagingVolName)/\(Phase2DeployGenerator.phase2CmdScriptFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .injectDrivers,
            description: "Копирование Unattend.xml (FinishSetup / OOBE) на \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(Phase2DeployGenerator.unattendXmlFileName)",
                "/Volumes/\(stagingVolName)/AsiWinStaging/\(Phase2DeployGenerator.unattendXmlFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .injectDrivers,
            description: "Копирование startnet.cmd для автозапуска Phase-2 WinPE на \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(Phase2DeployGenerator.startnetCmdFileName)",
                "/Volumes/\(stagingVolName)/AsiWinStaging/\(Phase2DeployGenerator.startnetCmdFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .injectDrivers,
            description: "Копирование службы верификации A/B слотов и здоровья (\(Phase2DeployGenerator.healthServiceScriptFileName)) на \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(Phase2DeployGenerator.healthServiceScriptFileName)",
                "/Volumes/\(stagingVolName)/AsiWinStaging/\(Phase2DeployGenerator.healthServiceScriptFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .injectDrivers,
            description: "Копирование динамического SpBcd-патчера (\(SpecializeXmlPatcher.standalonePatcherScriptFileName)) на \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(SpecializeXmlPatcher.standalonePatcherScriptFileName)",
                "/Volumes/\(stagingVolName)/AsiWinStaging/\(SpecializeXmlPatcher.standalonePatcherScriptFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .injectDrivers,
            description: "Копирование единого SetupComplete.cmd на \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/SetupComplete.cmd",
                "/Volumes/\(stagingVolName)/AsiWinStaging/SetupComplete.cmd"
            ],
            requiresRoot: true,
            destructive: true
        ))

        // Stage 5: Stage ASIBOOT0 Boot Stub, A/B Boot Slots, boot.cfg, boot_slots.json, APFS Stub/RecoveryApp & Privileged Reclaim Daemon
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Создание каталогов EFI/ASIWIN (slot_a, slot_b) и m1n1 на разделе WINESP",
            executable: "/bin/mkdir",
            arguments: ["-p", "/Volumes/WINESP/EFI/ASIWIN/slot_a", "/Volumes/WINESP/EFI/ASIWIN/slot_b", "/Volumes/WINESP/m1n1"],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Копирование загрузчика ASIBOOT0 (\(bootBinName), WIN_FLAGS=\(options.resolvedWinFlagsHex)) на WINESP",
            executable: "/bin/cp",
            arguments: [bootBinPath, "/Volumes/WINESP/EFI/ASIWIN/\(bootBinName)"],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Запись A/B слота A (/Volumes/WINESP/EFI/ASIWIN/slot_a/boot.bin)",
            executable: "/bin/cp",
            arguments: [bootBinPath, "/Volumes/WINESP/EFI/ASIWIN/slot_a/boot.bin"],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Запись A/B слота B (/Volumes/WINESP/EFI/ASIWIN/slot_b/boot.bin)",
            executable: "/bin/cp",
            arguments: [bootBinPath, "/Volumes/WINESP/EFI/ASIWIN/slot_b/boot.bin"],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Запись конфигурации EL2 профиля (\(BootConfigGenerator.bootCfgFileName)) на WINESP",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(BootConfigGenerator.bootCfgFileName)",
                "/Volumes/WINESP/EFI/ASIWIN/\(BootConfigGenerator.bootCfgFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Запись манифеста A/B слотов (\(BootConfigGenerator.bootSlotsFileName)) на WINESP",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(BootConfigGenerator.bootSlotsFileName)",
                "/Volumes/WINESP/EFI/ASIWIN/\(BootConfigGenerator.bootSlotsFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Зеркалирование ASIBOOT0 в /Volumes/WINESP/m1n1/boot.bin для автономного chainload m1n1-dev",
            executable: "/bin/cp",
            arguments: [bootBinPath, "/Volumes/WINESP/m1n1/boot.bin"],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Дублирование загрузчика \(bootBinName) в staging-раздел \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [bootBinPath, "/Volumes/\(stagingVolName)/AsiWinStaging/\(bootBinName)"],
            requiresRoot: true,
            destructive: true
        ))
        if !hollowStubBlocked {
            commands.append(PlannedCommand(
                stage: .stageBootStub,
                description: "Подготовка структуры AsiWin APFS Stub OS (/Volumes/\(stubVolName)/System/Library/CoreServices)",
                executable: "/bin/mkdir",
                arguments: ["-p", "/Volumes/\(stubVolName)/System/Library/CoreServices"],
                requiresRoot: true,
                destructive: true
            ))
            commands.append(PlannedCommand(
                stage: .stageBootStub,
                description: "Запись SystemVersion.plist в AsiWin APFS Stub OS (/Volumes/\(stubVolName))",
                executable: "/bin/cp",
                arguments: [
                    "\(stagingMetaDirectory)/stub/System/Library/CoreServices/SystemVersion.plist",
                    "/Volumes/\(stubVolName)/System/Library/CoreServices/SystemVersion.plist"
                ],
                requiresRoot: true,
                destructive: true
            ))
            commands.append(PlannedCommand(
                stage: .stageBootStub,
                description: "Запись PlatformSupport.plist в AsiWin APFS Stub OS (/Volumes/\(stubVolName))",
                executable: "/bin/cp",
                arguments: [
                    "\(stagingMetaDirectory)/stub/System/Library/CoreServices/PlatformSupport.plist",
                    "/Volumes/\(stubVolName)/System/Library/CoreServices/PlatformSupport.plist"
                ],
                requiresRoot: true,
                destructive: true
            ))
            commands.append(PlannedCommand(
                stage: .stageBootStub,
                description: "Копирование загрузчика ASIBOOT0 (\(bootBinName)) в AsiWin APFS Stub OS (/Volumes/\(stubVolName))",
                executable: "/bin/cp",
                arguments: [bootBinPath, "/Volumes/\(stubVolName)/\(bootBinName)"],
                requiresRoot: true,
                destructive: true
            ))
            commands.append(PlannedCommand(
                stage: .stageBootStub,
                description: "Установка 1-командного скрипта 1TR (/Volumes/\(stubVolName)/\(StubOSManager.setup1TRScriptFileName))",
                executable: "/bin/cp",
                arguments: [
                    "\(stagingMetaDirectory)/stub/\(StubOSManager.setup1TRScriptFileName)",
                    "/Volumes/\(stubVolName)/\(StubOSManager.setup1TRScriptFileName)"
                ],
                requiresRoot: true,
                destructive: true
            ))
            commands.append(PlannedCommand(
                stage: .stageBootStub,
                description: "Установка прав запуска (0755) на /Volumes/\(stubVolName)/\(StubOSManager.setup1TRScriptFileName)",
                executable: "/bin/chmod",
                arguments: ["755", "/Volumes/\(stubVolName)/\(StubOSManager.setup1TRScriptFileName)"],
                requiresRoot: true,
                destructive: true
            ))
        } else {
            // macOS 26+: NEVER crash writing to non-existent /Volumes/AsiWin; stage RecoveryApp install-config.json + Mach-O CTXR on WINESP!
            commands.append(PlannedCommand(
                stage: .stageBootStub,
                description: "Подготовка каталога RecoveryApp (macOS 26+ Mach-O CTXR) на WINESP",
                executable: "/bin/mkdir",
                arguments: ["-p", "/Volumes/WINESP/EFI/ASIWIN/Recovery"],
                requiresRoot: true,
                destructive: true
            ))
            commands.append(PlannedCommand(
                stage: .stageBootStub,
                description: "Копирование RecoveryApp install-config.json и Mach-O Stage-1 на WINESP",
                executable: "/bin/cp",
                arguments: ["-R", "\(stagingMetaDirectory)/recovery/.", "/Volumes/WINESP/EFI/ASIWIN/Recovery/"],
                requiresRoot: true,
                destructive: true
            ))
            commands.append(PlannedCommand(
                stage: .stageBootStub,
                description: "Копирование скрипта 1TR (\(StubOSManager.setup1TRScriptFileName)) на WINESP",
                executable: "/bin/cp",
                arguments: [
                    "\(stagingMetaDirectory)/stub/\(StubOSManager.setup1TRScriptFileName)",
                    "/Volumes/WINESP/EFI/ASIWIN/Recovery/\(StubOSManager.setup1TRScriptFileName)"
                ],
                requiresRoot: true,
                destructive: true
            ))
        }
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Запись состояния установки (\(StagingReclaimManager.installStateFileName)) на \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(StagingReclaimManager.installStateFileName)",
                "/Volumes/\(stagingVolName)/\(StagingReclaimManager.installStateFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Запись маркера отложенной очистки (\(StagingReclaimManager.cleanupPendingMarkerName)) на \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(StagingReclaimManager.cleanupPendingMarkerName)",
                "/Volumes/\(stagingVolName)/\(StagingReclaimManager.cleanupPendingMarkerName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Копирование скрипта маркера завершения Windows (\(StagingReclaimManager.firstBootScriptFileName)) на \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(StagingReclaimManager.firstBootScriptFileName)",
                "/Volumes/\(stagingVolName)/\(StagingReclaimManager.firstBootScriptFileName)"
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Подготовка системного каталога скрипта авто-возврата (/Library/Application Support/AsiWin)",
            executable: "/bin/mkdir",
            arguments: ["-p", "/Library/Application Support/AsiWin"],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Установка привилегированного скрипта авто-возврата \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(StagingReclaimManager.reclaimScriptFileName)",
                StagingReclaimManager.privilegedReclaimScriptPath
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Установка прав (0755) на системный скрипт авто-возврата",
            executable: "/bin/chmod",
            arguments: ["755", StagingReclaimManager.privilegedReclaimScriptPath],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Установка системного LaunchDaemon (\(StagingReclaimManager.launchDaemonPlistPath)) для root авто-возврата \(stagingVolName)",
            executable: "/bin/cp",
            arguments: [
                "\(stagingMetaDirectory)/\(StagingReclaimManager.launchDaemonPlistFileName)",
                StagingReclaimManager.launchDaemonPlistPath
            ],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Установка прав (0644) на LaunchDaemon \(StagingReclaimManager.launchDaemonLabel)",
            executable: "/bin/chmod",
            arguments: ["644", StagingReclaimManager.launchDaemonPlistPath],
            requiresRoot: true,
            destructive: true
        ))
        commands.append(PlannedCommand(
            stage: .stageBootStub,
            description: "Регистрация LaunchDaemon (\(StagingReclaimManager.launchDaemonLabel)) для авто-возврата \(stagingVolName) в macOS",
            executable: "/bin/launchctl",
            arguments: ["bootstrap", "system", StagingReclaimManager.launchDaemonPlistPath],
            requiresRoot: true,
            destructive: false
        ))

        // Stage 6: Verification (read-only)
        commands.append(PlannedCommand(
            stage: .verify,
            description: "Контрольная сумма SHA-256 загрузчика ASIBOOT0",
            executable: "/usr/bin/shasum",
            arguments: ["-a", "256", bootBinPath],
            requiresRoot: false,
            destructive: false
        ))
        commands.append(PlannedCommand(
            stage: .verify,
            description: "Финальная проверка GPT и разделов \(stagingVolName)/WINESP/ASIWIN_EL2_VAULT/WIN11/\(stubVolName) на \(physicalDisk)",
            executable: "/usr/sbin/diskutil",
            arguments: ["list", physicalDisk],
            requiresRoot: false,
            destructive: false
        ))

        return commands
    }

    private static func readQcow2VirtualSizeBytes(for image: WindowsImageInfo?) -> UInt64? {
        guard let img = image, img.kind == .qcow2 else { return nil }
        guard let fh = FileHandle(forReadingAtPath: img.path) else { return nil }
        defer { try? fh.close() }
        guard let hdr = try? fh.read(upToCount: 32), hdr.count >= 32 else { return nil }
        guard hdr[0] == 0x51, hdr[1] == 0x46, hdr[2] == 0x49, hdr[3] == 0xFB else { return nil }
        var size: UInt64 = 0
        for i in 24..<32 {
            size = (size << 8) | UInt64(hdr[i])
        }
        return size > 0 ? size : nil
    }

    // MARK: - 1TR Recovery & Rollback Guidance (Targets APFS Stub OS /Volumes/AsiWin — NEVER /Volumes/WIN11!)

    public static func buildRecoveryBootCommand(
        hardware: HardwareSnapshot?,
        assets: AssetInventory?,
        options: InstallOptions
    ) -> String {
        let bootBinName = hardware?.socProfile.bootBinName ?? StubOSManager.bootBinName(forSocId: hardware?.socProfile.socId)
        let _ = assets
        let kmutilCmd = StubOSManager.renderKmutilConfigureBootCommand(
            bootBinName: bootBinName,
            socId: hardware?.socProfile.socId
        )
        return "\(StubOSManager.oneCommand1TRInstruction())  # \(kmutilCmd) [PROFILE=\(options.bootProfile.rawValue), WIN_FLAGS=\(options.resolvedWinFlagsHex), Macintosh HD: Full Security]"
    }

    public static func buildRollbackGuidance(
        hardware: HardwareSnapshot?,
        plan: PartitionPlan?
    ) -> [String] {
        let apfsStore = plan?.apfsPhysicalStore ?? hardware?.primaryContainer?.apfsPhysicalStore ?? "disk0s2"
        let physicalDisk = HardwareInspector.baseWholeDisk(from: apfsStore)
        return [
            "1. macOS всегда остаётся на Full Security и полностью нетронутой: удерживайте кнопку питания Mac при включении и выберите «\(plan?.targetVolumeName ?? "Macintosh HD")».",
            "2. Временный раздел ASIWIN_TMP (сразу после Macintosh HD) удаляется автоматически после прохождения AsiWinHealthSvc в Windows 11 через системный LaunchDaemon (\(StagingReclaimManager.launchDaemonLabel)).",
            "3. Раздел ASIWIN_EL2_VAULT (64 МБ, fTPM/NVRAM) защищён от случайного удаления — НЕ удаляйте его, если включён BitLocker и вы планируете переустановку с сохранением ключей.",
            "4. Чтобы удалить разделы Windows 11 (ASIWIN_TMP, WINESP, WIN11 и APFS Stub OS AsiWin) вручную и полностью вернуть место в macOS, выполните:",
            "   diskutil list \(physicalDisk)  # найдите идентификаторы ASIWIN_TMP, WINESP, WIN11 и APFS-контейнер AsiWin",
            "   sudo diskutil apfs deleteContainer <ASIWIN_STUB_CONTAINER>  # удаляет ТОЛЬКО Stub OS AsiWin",
            "   sudo diskutil eraseVolume free none <WIN11_PARTITION>",
            "   sudo diskutil eraseVolume free none <WINESP_PARTITION>",
            "   sudo diskutil eraseVolume free none <ASIWIN_TMP_PARTITION>",
            "5. Расширьте контейнер APFS обратно на весь диск без потери данных:",
            "   sudo diskutil apfs resizeContainer \(apfsStore) 0",
            "6. Политика безопасности Macintosh HD не изменялась (Full Security сохранена)."
        ]
    }
}
