import Foundation

// MARK: - Execution & Safety Mode

public enum ExecutionMode: String, Codable, CaseIterable, Sendable {
    case dryRun = "DRY-RUN"
    case live = "LIVE"

    public var displayTitle: String {
        switch self {
        case .dryRun: return "Симуляция (Dry-Run)"
        case .live: return "Реальная установка (Live)"
        }
    }

    public var isDestructive: Bool {
        self == .live
    }
}

// MARK: - Trace Logging

public enum TraceLevel: String, Codable, CaseIterable, Sendable, Comparable {
    case trace = "TRACE"
    case debug = "DEBUG"
    case cmd = "CMD"
    case stdout = "STDOUT"
    case stderr = "STDERR"
    case info = "INFO"
    case warn = "WARN"
    case error = "ERROR"
    case assert = "ASSERT"

    public var severityOrder: Int {
        switch self {
        case .trace: return 0
        case .debug: return 1
        case .cmd: return 2
        case .stdout: return 3
        case .stderr: return 4
        case .info: return 5
        case .warn: return 6
        case .error: return 7
        case .assert: return 8
        }
    }

    public static func < (lhs: TraceLevel, rhs: TraceLevel) -> Bool {
        lhs.severityOrder < rhs.severityOrder
    }
}

public enum PipelineStage: String, Codable, CaseIterable, Identifiable, Sendable {
    case preflight = "PREFLIGHT"
    case partition = "PARTITION"
    case deployImage = "DEPLOY"
    case injectDrivers = "DRIVERS"
    case stageBootStub = "BOOTSTUB"
    case verify = "VERIFY"

    public var id: String { rawValue }

    public var stepNumber: Int {
        switch self {
        case .preflight: return 1
        case .partition: return 2
        case .deployImage: return 3
        case .injectDrivers: return 4
        case .stageBootStub: return 5
        case .verify: return 6
        }
    }

    public var title: String {
        switch self {
        case .preflight: return "Проверка системы и безопасности"
        case .partition: return "Авто-разметка APFS / ASIWIN_TMP / WINESP / WIN11 / AsiWin"
        case .deployImage: return "Развёртывание Windows 11 ARM64"
        case .injectDrivers: return "Драйверы, Vulkan ICD и прошивки"
        case .stageBootStub: return "Подготовка загрузчика ASIBOOT0"
        case .verify: return "Финальная верификация и отчёт"
        }
    }

    public var shortTitle: String {
        switch self {
        case .preflight: return "Preflight"
        case .partition: return "Разметка"
        case .deployImage: return "Образ Win11"
        case .injectDrivers: return "Драйверы"
        case .stageBootStub: return "Загрузчик"
        case .verify: return "Проверка"
        }
    }

    public var sfSymbol: String {
        switch self {
        case .preflight: return "checkmark.shield"
        case .partition: return "internaldrive"
        case .deployImage: return "opticaldiscdrive"
        case .injectDrivers: return "cpu"
        case .stageBootStub: return "bolt.horizontal.circle"
        case .verify: return "checklist"
        }
    }
}

public enum StageStatus: String, Codable, Sendable {
    case pending
    case running
    case succeeded
    case warning
    case failed
    case skipped
}

public struct TraceEntry: Identifiable, Codable, Sendable {
    public let id: UUID
    public let timestamp: Date
    public let elapsedMs: Int64
    public let level: TraceLevel
    public let stage: PipelineStage
    public let message: String
    public let command: String?
    public let exitCode: Int32?

    public init(
        id: UUID = UUID(),
        timestamp: Date = Date(),
        elapsedMs: Int64,
        level: TraceLevel,
        stage: PipelineStage,
        message: String,
        command: String? = nil,
        exitCode: Int32? = nil
    ) {
        self.id = id
        self.timestamp = timestamp
        self.elapsedMs = elapsedMs
        self.level = level
        self.stage = stage
        self.message = message
        self.command = command
        self.exitCode = exitCode
    }
}

// MARK: - Hardware & Disk Snapshot

public struct SoCProfileInfo: Codable, Equatable, Sendable {
    public let socId: String          // e.g. "t8112", "t6041"
    public let marketingName: String  // e.g. "Apple M2", "Apple M4 Max"
    public let bootBinName: String    // e.g. "asiwin-t8112-boot.bin"
    public let wifiChip: String       // e.g. "bcm4387c2", "bcm4388c2"
    public let supported: Bool
    public let liveVerified: Bool

    public init(
        socId: String,
        marketingName: String,
        bootBinName: String,
        wifiChip: String,
        supported: Bool,
        liveVerified: Bool
    ) {
        self.socId = socId
        self.marketingName = marketingName
        self.bootBinName = bootBinName
        self.wifiChip = wifiChip
        self.supported = supported
        self.liveVerified = liveVerified
    }
}

public struct MacBoardProfile: Codable, Equatable, Sendable {
    public let modelIdentifier: String          // e.g. "Mac14,2" or "Mac14,15"
    public let boardId: String                  // e.g. "j413" or "j415"
    public let marketingModel: String           // e.g. "MacBook Air 13\" (M2)" or "MacBook Air 15\" (M2)"
    public let screenWidth: Int                 // 2560 (J413) or 2880 (J415)
    public let screenHeight: Int                // 1664 (J413) or 1864 (J415)
    public let speakerCount: Int                // 4 (J413) or 6 (J415)
    public let tpmtFirmwareName: String         // "tpmtfw-j413.bin" or "tpmtfw-j415.bin"
    public let defaultWlanBoardCodename: String // "hokkaido" (J413) or "snake" (J415)
    public let ispSetfileName: String           // "isp-setfile-j413.bin" or "isp-setfile-j415.bin"
    public let topFirmwareCarveoutMiB: UInt64   // 576 MiB (J413) or 608 MiB (J415)

    public init(
        modelIdentifier: String,
        boardId: String,
        marketingModel: String,
        screenWidth: Int,
        screenHeight: Int,
        speakerCount: Int,
        tpmtFirmwareName: String,
        defaultWlanBoardCodename: String,
        ispSetfileName: String,
        topFirmwareCarveoutMiB: UInt64
    ) {
        self.modelIdentifier = modelIdentifier
        self.boardId = boardId
        self.marketingModel = marketingModel
        self.screenWidth = screenWidth
        self.screenHeight = screenHeight
        self.speakerCount = speakerCount
        self.tpmtFirmwareName = tpmtFirmwareName
        self.defaultWlanBoardCodename = defaultWlanBoardCodename
        self.ispSetfileName = ispSetfileName
        self.topFirmwareCarveoutMiB = topFirmwareCarveoutMiB
    }
}

public struct GuestRAMBudget: Codable, Equatable, Sendable {
    public let hostRAMBytes: UInt64
    public let hostRAMGiB: Int
    public let guestBaseAddress: UInt64         // 0x808000000 (standalone) or 0x810000000 (tethered)
    public let guestCeilingAddress: UInt64      // e.g. 0xBDC000000 on 16 GiB J413
    public let guestRAMBytes: UInt64            // Strictly 32 MiB aligned
    public let guestRAMMiB: UInt64
    public let guestRAMGiB: Double
    public let reservedBottomMiB: UInt64        // iBoot + ADT + m1n1 + SEPFW + EL2 heap
    public let reservedTopMiB: UInt64           // TZ0 + HW VRAM + shadow FB + tpmtfw
    public let isStandalone: Bool

    public init(
        hostRAMBytes: UInt64,
        hostRAMGiB: Int,
        guestBaseAddress: UInt64,
        guestCeilingAddress: UInt64,
        guestRAMBytes: UInt64,
        guestRAMMiB: UInt64,
        guestRAMGiB: Double,
        reservedBottomMiB: UInt64,
        reservedTopMiB: UInt64,
        isStandalone: Bool
    ) {
        self.hostRAMBytes = hostRAMBytes
        self.hostRAMGiB = hostRAMGiB
        self.guestBaseAddress = guestBaseAddress
        self.guestCeilingAddress = guestCeilingAddress
        self.guestRAMBytes = guestRAMBytes
        self.guestRAMMiB = guestRAMMiB
        self.guestRAMGiB = guestRAMGiB
        self.reservedBottomMiB = reservedBottomMiB
        self.reservedTopMiB = reservedTopMiB
        self.isStandalone = isStandalone
    }
}

public struct LeftoverPartitionSlice: Identifiable, Codable, Equatable, Sendable {
    public var id: String { deviceIdentifier }
    public let deviceIdentifier: String       // e.g. "disk0s4"
    public let volumeName: String             // e.g. "WINESP", "WIN11", "ASIWIN_TMP"
    public let contentType: String            // e.g. "Microsoft Basic Data"
    public let sizeBytes: UInt64
    public let mountPoint: String?
    public let isExplicitAsiWinLabel: Bool

    public init(
        deviceIdentifier: String,
        volumeName: String,
        contentType: String,
        sizeBytes: UInt64,
        mountPoint: String? = nil,
        isExplicitAsiWinLabel: Bool = true
    ) {
        self.deviceIdentifier = deviceIdentifier
        self.volumeName = volumeName
        self.contentType = contentType
        self.sizeBytes = sizeBytes
        self.mountPoint = mountPoint
        self.isExplicitAsiWinLabel = isExplicitAsiWinLabel
    }
}

public struct PreviousInstallResidue: Codable, Equatable, Sendable {
    public let physicalDisk: String           // e.g. "disk0"
    public let apfsPhysicalStore: String      // e.g. "disk0s2"
    public let slices: [LeftoverPartitionSlice]
    public let unallocatedFreeBytes: UInt64

    public var sliceBytes: UInt64 {
        slices.reduce(0) { $0 + $1.sizeBytes }
    }

    public var totalReclaimableBytes: UInt64 {
        sliceBytes + unallocatedFreeBytes
    }

    public var hasResidue: Bool {
        !slices.isEmpty || unallocatedFreeBytes >= 512 * 1_048_576
    }

    public var summaryDescription: String {
        var parts = slices.map { slice -> String in
            let label = slice.volumeName.isEmpty ? "незавершённый раздел" : slice.volumeName
            return "\(label) (\(slice.deviceIdentifier), \(ByteFormat.gib(slice.sizeBytes)))"
        }
        if unallocatedFreeBytes >= 512 * 1_048_576 {
            parts.append("неразмеченное место (\(ByteFormat.gib(unallocatedFreeBytes)))")
        }
        return parts.joined(separator: " + ")
    }

    public init(
        physicalDisk: String,
        apfsPhysicalStore: String,
        slices: [LeftoverPartitionSlice],
        unallocatedFreeBytes: UInt64 = 0
    ) {
        self.physicalDisk = physicalDisk
        self.apfsPhysicalStore = apfsPhysicalStore
        self.slices = slices
        self.unallocatedFreeBytes = unallocatedFreeBytes
    }
}

public struct DiskContainerInfo: Identifiable, Codable, Equatable, Sendable {
    public var id: String { containerDisk }
    public let physicalDisk: String       // e.g. "disk0"
    public let containerDisk: String      // e.g. "disk3"
    public let apfsPhysicalStore: String  // e.g. "disk0s2"
    public let volumeName: String         // e.g. "Macintosh HD"
    public let totalBytes: UInt64
    public let usedBytes: UInt64
    public let freeBytes: UInt64
    public let isInternal: Bool
    public let hasExistingWin11: Bool
    public let existingWin11Partition: String?
    public let hasExistingStaging: Bool
    public let existingStagingPartition: String?
    public let residue: PreviousInstallResidue?
    /// Authoritative APFS kernel lower bound (`MinimumSizeNoGuard` from `diskutil apfs resizeContainer <store> limits -plist`).
    /// Nil in synthetic unit tests where live `diskutil limits` was not queried.
    public let apfsMinShrinkBytes: UInt64?

    public var reclaimableResidueBytes: UInt64 {
        residue?.totalReclaimableBytes ?? 0
    }

    public var effectiveTotalBytesAfterCleanup: UInt64 {
        totalBytes + reclaimableResidueBytes
    }

    public var effectiveFreeBytesAfterCleanup: UInt64 {
        freeBytes + reclaimableResidueBytes
    }

    /// Maximum bytes that macOS APFS kernel will physically allow carving from this container
    /// (after reclaiming adjacent residue and keeping a 1 GiB APFS metadata cushion above `MinimumSizeNoGuard`).
    public var physicalShrinkableBytes: UInt64? {
        guard let minShrink = apfsMinShrinkBytes else { return nil }
        let cushion: UInt64 = 1_073_741_824 // 1 GiB APFS tree cushion
        let floorBytes = minShrink + cushion
        let effTotal = effectiveTotalBytesAfterCleanup
        return effTotal > floorBytes ? (effTotal - floorBytes) : 0
    }

    public init(
        physicalDisk: String,
        containerDisk: String,
        apfsPhysicalStore: String,
        volumeName: String,
        totalBytes: UInt64,
        usedBytes: UInt64,
        freeBytes: UInt64,
        isInternal: Bool,
        hasExistingWin11: Bool = false,
        existingWin11Partition: String? = nil,
        hasExistingStaging: Bool = false,
        existingStagingPartition: String? = nil,
        residue: PreviousInstallResidue? = nil,
        apfsMinShrinkBytes: UInt64? = nil
    ) {
        self.physicalDisk = physicalDisk
        self.containerDisk = containerDisk
        self.apfsPhysicalStore = apfsPhysicalStore
        self.volumeName = volumeName
        self.totalBytes = totalBytes
        self.usedBytes = usedBytes
        self.freeBytes = freeBytes
        self.isInternal = isInternal
        self.hasExistingWin11 = hasExistingWin11
        self.existingWin11Partition = existingWin11Partition
        self.hasExistingStaging = hasExistingStaging
        self.existingStagingPartition = existingStagingPartition
        self.residue = residue
        self.apfsMinShrinkBytes = apfsMinShrinkBytes
    }
}

public struct StagingPartitionInfo: Codable, Equatable, Sendable {
    public let deviceIdentifier: String       // e.g. "disk0s4"
    public let physicalDisk: String           // e.g. "disk0"
    public let volumeName: String             // "ASIWIN_TMP"
    public let mountPoint: String?            // e.g. "/Volumes/ASIWIN_TMP"
    public let sizeBytes: UInt64
    public let apfsPhysicalStore: String      // e.g. "disk0s2" to expand on reclaim
    public let partitionGuid: String?         // GPT Unique Partition GUID ("DiskUUID" / "Disk / Partition UUID")
    public let installStatePresent: Bool
    public let completionMarkerPresent: Bool
    public let completionMarkerPath: String?
    public let launchAgentInstalled: Bool

    public init(
        deviceIdentifier: String,
        physicalDisk: String,
        volumeName: String = PartitionPlan.stagingVolumeName,
        mountPoint: String? = nil,
        sizeBytes: UInt64,
        apfsPhysicalStore: String,
        partitionGuid: String? = nil,
        installStatePresent: Bool = false,
        completionMarkerPresent: Bool = false,
        completionMarkerPath: String? = nil,
        launchAgentInstalled: Bool = false
    ) {
        self.deviceIdentifier = deviceIdentifier
        self.physicalDisk = physicalDisk
        self.volumeName = volumeName
        self.mountPoint = mountPoint
        self.sizeBytes = sizeBytes
        self.apfsPhysicalStore = apfsPhysicalStore
        self.partitionGuid = partitionGuid.map { Phase2DeployGenerator.normalizeGuid($0) }
        self.installStatePresent = installStatePresent
        self.completionMarkerPresent = completionMarkerPresent
        self.completionMarkerPath = completionMarkerPath
        self.launchAgentInstalled = launchAgentInstalled
    }
}

public struct StagingInstallState: Codable, Equatable, Sendable {
    public let schemaVersion: Int
    public let createdAt: Date
    public let socId: String
    public let modelIdentifier: String
    public let apfsPhysicalStore: String
    public let physicalDisk: String
    public let targetVolumeName: String
    public let stagingVolumeName: String
    public let stagingSizeBytes: UInt64
    public let win11SizeBytes: UInt64
    public let bootBinName: String
    public let el2FlagsHex: String
    public let expectedCompletionMarkerPath: String
    public let expectedWinEspMarkerPath: String
    public let cleanupPending: Bool
    public let expectedStagingPartitionGuid: String?
    public let win11PartitionGuid: String?
    public let winEspPartitionGuid: String?
    public let stubOsPartitionGuid: String?

    public init(
        schemaVersion: Int = 2,
        createdAt: Date = Date(),
        socId: String,
        modelIdentifier: String,
        apfsPhysicalStore: String,
        physicalDisk: String,
        targetVolumeName: String,
        stagingVolumeName: String = PartitionPlan.stagingVolumeName,
        stagingSizeBytes: UInt64,
        win11SizeBytes: UInt64,
        bootBinName: String,
        el2FlagsHex: String,
        expectedCompletionMarkerPath: String = "ASIWIN_INSTALL_COMPLETE.json",
        expectedWinEspMarkerPath: String = "EFI/ASIWIN/install_complete.flag",
        cleanupPending: Bool = true,
        expectedStagingPartitionGuid: String? = nil,
        win11PartitionGuid: String? = nil,
        winEspPartitionGuid: String? = nil,
        stubOsPartitionGuid: String? = nil
    ) {
        self.schemaVersion = schemaVersion
        self.createdAt = createdAt
        self.socId = socId
        self.modelIdentifier = modelIdentifier
        self.apfsPhysicalStore = apfsPhysicalStore
        self.physicalDisk = physicalDisk
        self.targetVolumeName = targetVolumeName
        self.stagingVolumeName = stagingVolumeName
        self.stagingSizeBytes = stagingSizeBytes
        self.win11SizeBytes = win11SizeBytes
        self.bootBinName = bootBinName
        self.el2FlagsHex = el2FlagsHex
        self.expectedCompletionMarkerPath = expectedCompletionMarkerPath
        self.expectedWinEspMarkerPath = expectedWinEspMarkerPath
        self.cleanupPending = cleanupPending
        self.expectedStagingPartitionGuid = expectedStagingPartitionGuid.map { Phase2DeployGenerator.normalizeGuid($0) }
        self.win11PartitionGuid = win11PartitionGuid.map { Phase2DeployGenerator.normalizeGuid($0) }
        self.winEspPartitionGuid = winEspPartitionGuid.map { Phase2DeployGenerator.normalizeGuid($0) }
        self.stubOsPartitionGuid = stubOsPartitionGuid.map { Phase2DeployGenerator.normalizeGuid($0) }
    }
}

public struct HardwareSnapshot: Codable, Equatable, Sendable {
    public let capturedAt: Date
    public let modelIdentifier: String    // e.g. "Mac14,2"
    public let serialNumber: String       // e.g. "C02EXAMPLE"
    public let cpuBrand: String
    public let architecture: String       // "arm64"
    public let ramBytes: UInt64
    public let macOSVersion: String
    public let macOSBuild: String
    public let socProfile: SoCProfileInfo
    public let boardProfile: MacBoardProfile?
    public let guestRAMBudget: GuestRAMBudget?
    public let sipStatus: String
    public let fileVaultEnabled: Bool
    public let onACPower: Bool
    public let batteryPercent: Int?
    public let localSnapshotsCount: Int
    public let primaryContainer: DiskContainerInfo?
    public let eligibleContainers: [DiskContainerInfo]
    public let detectedStagingPartition: StagingPartitionInfo?
    public let wimlibPath: String?
    public let qemuImgPath: String?

    public init(
        capturedAt: Date = Date(),
        modelIdentifier: String,
        serialNumber: String,
        cpuBrand: String,
        architecture: String,
        ramBytes: UInt64,
        macOSVersion: String,
        macOSBuild: String,
        socProfile: SoCProfileInfo,
        boardProfile: MacBoardProfile? = nil,
        guestRAMBudget: GuestRAMBudget? = nil,
        sipStatus: String,
        fileVaultEnabled: Bool,
        onACPower: Bool,
        batteryPercent: Int?,
        localSnapshotsCount: Int,
        primaryContainer: DiskContainerInfo?,
        eligibleContainers: [DiskContainerInfo] = [],
        detectedStagingPartition: StagingPartitionInfo? = nil,
        wimlibPath: String?,
        qemuImgPath: String?
    ) {
        self.capturedAt = capturedAt
        self.modelIdentifier = modelIdentifier
        self.serialNumber = serialNumber
        self.cpuBrand = cpuBrand
        self.architecture = architecture
        self.ramBytes = ramBytes
        self.macOSVersion = macOSVersion
        self.macOSBuild = macOSBuild
        self.socProfile = socProfile
        let resolvedBoard = boardProfile ?? HardwareInspector.resolveBoardProfile(modelIdentifier: modelIdentifier)
        self.boardProfile = resolvedBoard
        self.guestRAMBudget = guestRAMBudget ?? HardwareInspector.computeGuestRAMBudget(
            hostRAMBytes: ramBytes,
            boardProfile: resolvedBoard,
            isStandalone: true
        )
        self.sipStatus = sipStatus
        self.fileVaultEnabled = fileVaultEnabled
        self.onACPower = onACPower
        self.batteryPercent = batteryPercent
        self.localSnapshotsCount = localSnapshotsCount
        self.primaryContainer = primaryContainer
        if eligibleContainers.isEmpty, let primary = primaryContainer {
            self.eligibleContainers = [primary]
        } else {
            self.eligibleContainers = eligibleContainers
        }
        self.detectedStagingPartition = detectedStagingPartition
        self.wimlibPath = wimlibPath
        self.qemuImgPath = qemuImgPath
    }
}

// MARK: - Windows Image Source

public enum WindowsImageKind: String, Codable, Sendable {
    case iso = "ISO"
    case wim = "WIM"
    case esd = "ESD"
    case qcow2 = "QCOW2"
    case rawImg = "IMG"
    case unknown = "UNKNOWN"

    public var displayBadge: String {
        switch self {
        case .iso: return "Windows 11 ISO"
        case .wim: return "WIM Image"
        case .esd: return "ESD Image"
        case .qcow2: return "Pre-Installed QCOW2"
        case .rawImg: return "Bootable Raw IMG"
        case .unknown: return "Неизвестный формат"
        }
    }
}

public struct WimEdition: Identifiable, Codable, Equatable, Sendable {
    public var id: Int { index }
    public let index: Int
    public let name: String
    public let architecture: String
    public let sizeBytes: UInt64

    public init(index: Int, name: String, architecture: String, sizeBytes: UInt64) {
        self.index = index
        self.name = name
        self.architecture = architecture
        self.sizeBytes = sizeBytes
    }
}

public struct WindowsImageInfo: Identifiable, Codable, Equatable, Sendable {
    public var id: String { path }
    public let path: String
    public let fileName: String
    public let kind: WindowsImageKind
    public let fileSizeBytes: UInt64
    public let isARM64Verified: Bool
    public let magicSummary: String
    public let sha256Prefix: String?
    public let editions: [WimEdition]
    public let isRecommended: Bool

    public init(
        path: String,
        fileName: String,
        kind: WindowsImageKind,
        fileSizeBytes: UInt64,
        isARM64Verified: Bool,
        magicSummary: String,
        sha256Prefix: String? = nil,
        editions: [WimEdition] = [],
        isRecommended: Bool = false
    ) {
        self.path = path
        self.fileName = fileName
        self.kind = kind
        self.fileSizeBytes = fileSizeBytes
        self.isARM64Verified = isARM64Verified
        self.magicSummary = magicSummary
        self.sha256Prefix = sha256Prefix
        self.editions = editions
        self.isRecommended = isRecommended
    }
}

// MARK: - Partition & Install Options

public struct PartitionPlan: Codable, Equatable, Sendable {
    public static let minMacOSFreeReserveBytes: UInt64 = 25 * 1024 * 1024 * 1024    // 25 GiB hard safety floor
    public static let minWindowsSizeBytes: UInt64 = 40 * 1024 * 1024 * 1024         // 40 GiB minimum Win11 (4Kn NTFS)
    public static let maxWindowsSizeBytes: UInt64 = 1_843 * 1024 * 1024 * 1024      // ~1.8 TiB upper cap (2 TB SSDs)
    public static let defaultWinEspBytes: UInt64 = 300 * 1024 * 1024                // 300 MiB FAT32 WINESP (EFI GPT type)
    public static let winEspGptTypeGuid: String = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
    public static let win11GptTypeGuid: String = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
    public static let minStagingBytes: UInt64 = 8 * 1024 * 1024 * 1024              // 8 GiB minimum ASIWIN_TMP (ExFAT)
    public static let maxStagingBytes: UInt64 = 10 * 1024 * 1024 * 1024             // 10 GiB maximum ASIWIN_TMP (ExFAT)
    public static let defaultStagingBytes: UInt64 = 8 * 1024 * 1024 * 1024          // 8 GiB default ASIWIN_TMP (ExFAT)
    public static let stagingVolumeName: String = "ASIWIN_TMP"
    public static let defaultStagingFormat: String = "ExFAT"
    public static let defaultStubOsBytes: UInt64 = StubOSManager.stubSizeBytes      // 2.5 GiB AsiWin APFS Stub OS
    public static let stubOsVolumeName: String = StubOSManager.stubVolumeName       // "AsiWin"
    public static let stubOsFormat: String = "APFS"

    public let apfsPhysicalStore: String
    public let targetVolumeName: String
    public let currentContainerBytes: UInt64
    public let targetMacOSContainerBytes: UInt64
    public let winEspBytes: UInt64
    public let win11Bytes: UInt64
    public let stagingBytes: UInt64
    public let stagingVolumeName: String
    public let stagingFormat: String
    public let stubOsBytes: UInt64
    public let stubOsVolumeName: String
    public let stubOsFormat: String
    public let macOSRemainingFreeBytes: UInt64
    public let isAutoSelected: Bool

    public var totalCarvedBytes: UInt64 {
        stagingBytes + winEspBytes + win11Bytes + stubOsBytes
    }

    public var macOSFreeAfterReclaimBytes: UInt64 {
        macOSRemainingFreeBytes + stagingBytes
    }

    public init(
        apfsPhysicalStore: String,
        targetVolumeName: String = "Macintosh HD",
        currentContainerBytes: UInt64,
        targetMacOSContainerBytes: UInt64,
        winEspBytes: UInt64 = PartitionPlan.defaultWinEspBytes,
        win11Bytes: UInt64,
        stagingBytes: UInt64 = PartitionPlan.defaultStagingBytes,
        stagingVolumeName: String = PartitionPlan.stagingVolumeName,
        stagingFormat: String = PartitionPlan.defaultStagingFormat,
        stubOsBytes: UInt64 = PartitionPlan.defaultStubOsBytes,
        stubOsVolumeName: String = PartitionPlan.stubOsVolumeName,
        stubOsFormat: String = PartitionPlan.stubOsFormat,
        macOSRemainingFreeBytes: UInt64,
        isAutoSelected: Bool
    ) {
        self.apfsPhysicalStore = apfsPhysicalStore
        self.targetVolumeName = targetVolumeName
        self.currentContainerBytes = currentContainerBytes
        self.targetMacOSContainerBytes = targetMacOSContainerBytes
        self.winEspBytes = winEspBytes
        self.win11Bytes = win11Bytes
        self.stagingBytes = stagingBytes
        self.stagingVolumeName = stagingVolumeName
        self.stagingFormat = stagingFormat
        self.stubOsBytes = stubOsBytes
        self.stubOsVolumeName = stubOsVolumeName
        self.stubOsFormat = stubOsFormat
        self.macOSRemainingFreeBytes = macOSRemainingFreeBytes
        self.isAutoSelected = isAutoSelected
    }
}

public struct InstallOptions: Codable, Equatable, Sendable {
    public var mode: ExecutionMode = .dryRun
    public var windowsSizeGiB: Double = 55.0
    public var selectedWimIndex: Int = 1
    public var adminUser: String = "User"
    public var timezone: String = TimeZone.current.identifier
    public var standaloneWinFlagsHex: String = VendorFirmwareExtractor.defaultStandaloneWinFlagsHex
    public var injectSignedDrivers: Bool = true
    public var injectVulkanICD: Bool = true
    public var extractMacFirmware: Bool = true
    public var installBootGuard: Bool = true
    // Dev / Bring-up opt-in EL2 flags (default safe Gate G1 = base 0xF)
    public var enableTPM2: Bool = true
    public var enablePowerMMIO: Bool = false
    public var enableAudioMMIO: Bool = false
    public var enableCameraMMIO: Bool = false
    public var enableExtDPPort1: Bool = false
    public var enableHardwareTSO: Bool = false
    public var enableModernStandbyS0ix: Bool = false
    public var confirmRealMacOSVolumeGroup: Bool = false
    public var verboseCommandTracing: Bool = true
    public var customRepoRoot: String? = nil

    public init() {}

    public var computedEl2FlagsHex: String {
        var flags: UInt64 = 0xF // Base verified G1: PCIE | XHCI | ANS | MTP
        if enableTPM2 { flags |= (1 << 5) }
        if enableHardwareTSO { flags |= (1 << 6) }
        if enablePowerMMIO { flags |= (1 << 7) }
        if enableAudioMMIO { flags |= (1 << 8) }
        if enableCameraMMIO { flags |= (1 << 9) }
        if enableExtDPPort1 { flags |= (1 << 10) }
        return String(format: "0x%llX", flags)
    }
}

// MARK: - Safety & Preflight Findings

public enum PreflightSeverity: String, Codable, Sendable {
    case pass = "PASS"
    case warning = "WARN"
    case blocker = "BLOCKER"
}

public struct PreflightCheckResult: Identifiable, Codable, Equatable, Sendable {
    public let id: String
    public let title: String
    public let detail: String
    public let severity: PreflightSeverity

    public init(id: String, title: String, detail: String, severity: PreflightSeverity) {
        self.id = id
        self.title = title
        self.detail = detail
        self.severity = severity
    }
}

public struct PlannedCommand: Identifiable, Codable, Equatable, Sendable {
    public let id: UUID
    public let stage: PipelineStage
    public let description: String
    public let executable: String
    public let arguments: [String]
    public let requiresRoot: Bool
    public let destructive: Bool

    public init(
        id: UUID = UUID(),
        stage: PipelineStage,
        description: String,
        executable: String,
        arguments: [String],
        requiresRoot: Bool = false,
        destructive: Bool = false
    ) {
        self.id = id
        self.stage = stage
        self.description = description
        self.executable = executable
        self.arguments = arguments
        self.requiresRoot = requiresRoot
        self.destructive = destructive
    }

    public var renderedCommandLine: String {
        let quoteIfNeeded: (String) -> String = { token in
            if token.contains(" ") || token.contains("'") || token.contains("\"") {
                return "'\(token.replacingOccurrences(of: "'", with: "'\\''"))'"
            }
            return token
        }
        let quotedExe = quoteIfNeeded(executable)
        let escaped = arguments.map(quoteIfNeeded)
        return ([quotedExe] + escaped).joined(separator: " ")
    }
}

public struct StageProgressState: Identifiable, Codable, Equatable, Sendable {
    public var id: PipelineStage { stage }
    public let stage: PipelineStage
    public var status: StageStatus
    public var progress: Double
    public var detail: String
    public var durationMs: Int64?

    public init(
        stage: PipelineStage,
        status: StageStatus = .pending,
        progress: Double = 0.0,
        detail: String = "Ожидание",
        durationMs: Int64? = nil
    ) {
        self.stage = stage
        self.status = status
        self.progress = progress
        self.detail = detail
        self.durationMs = durationMs
    }
}

public struct AssetInventory: Codable, Equatable, Sendable {
    public static let expectedSignedDriverBundles: [String] = [
        "AppleAgx",
        "AppleAne",
        "AppleAns",
        "AppleAudio",
        "AppleBt",
        "AppleCamera",
        "AppleInput",
        "AppleMedia",
        "ApplePower",
        "AppleWlanBt"
    ]

    public static let expectedAppleMediaCompanionDll = "AppleMediaMft.dll"
    public static let optionalWddmDriverBundle = "AppleAgxWddm"
    public static let expectedBorealisUmdFiles: [String] = [
        "AuroraD3D11Triton.dll",
        "AuroraD3D12.dll",
        "AuroraD3D12_arm64.dll",
        "AuroraD3D12_ec.dll",
        "vulkan_asahi.dll",
        "dxvk_d3d11.dll",
        "dxvk_dxgi.dll",
        "asahi_d3dkmt_icd.json"
    ]

    public static var expectedSignedDriverCount: Int { expectedSignedDriverBundles.count }

    public let repoRoot: String?
    public let standaloneBundleRoot: String?
    public let bootBinPath: String?
    public let bootBinValid: Bool
    public let bootBinSummary: String
    public let signedDriversDir: String?
    public let signedDriverCount: Int
    public let signedDriverNames: [String]
    public let signedInfCount: Int
    public let appleBtInfPresent: Bool
    public let appleBtBundlePresent: Bool
    public let appleMediaMftPresent: Bool
    public let appleAneBundlePresent: Bool
    public let appleAgxWddmDir: String?
    public let appleAgxWddmPresent: Bool
    public let borealisUmdDir: String?
    public let borealisUmdFiles: [String]
    public let borealisVulkanIcdPresent: Bool
    public let vulkanIcdPresent: Bool
    public let testCertPath: String?
    public let driverManifestPath: String?
    public let firmwarePackDir: String?
    public let firmwarePackValid: Bool
    public let firmwarePackSummary: String
    public let bootGuardScriptPath: String?
    public let firmwareCollectorPath: String?
    public let packBootScriptPath: String?
    public let asiwinDiagPath: String?

    public var hasAnyVulkanIcd: Bool {
        vulkanIcdPresent || borealisVulkanIcdPresent
    }

    public var missingExpectedDriverBundles: [String] {
        guard !signedDriverNames.isEmpty else { return [] }
        let presentLower = Set(signedDriverNames.map { $0.lowercased() })
        return Self.expectedSignedDriverBundles.filter { !presentLower.contains($0.lowercased()) }
    }

    public var hasCompleteDriverSet: Bool {
        signedDriverCount >= Self.expectedSignedDriverCount && missingExpectedDriverBundles.isEmpty
    }

    public init(
        repoRoot: String?,
        standaloneBundleRoot: String? = nil,
        bootBinPath: String?,
        bootBinValid: Bool,
        bootBinSummary: String,
        signedDriversDir: String?,
        signedDriverCount: Int,
        signedDriverNames: [String] = [],
        signedInfCount: Int = 0,
        appleBtInfPresent: Bool = false,
        appleBtBundlePresent: Bool = false,
        appleMediaMftPresent: Bool = false,
        appleAneBundlePresent: Bool = false,
        appleAgxWddmDir: String? = nil,
        appleAgxWddmPresent: Bool = false,
        borealisUmdDir: String? = nil,
        borealisUmdFiles: [String] = [],
        borealisVulkanIcdPresent: Bool = false,
        vulkanIcdPresent: Bool,
        testCertPath: String? = nil,
        driverManifestPath: String? = nil,
        firmwarePackDir: String? = nil,
        firmwarePackValid: Bool = false,
        firmwarePackSummary: String = "",
        bootGuardScriptPath: String?,
        firmwareCollectorPath: String?,
        packBootScriptPath: String? = nil,
        asiwinDiagPath: String? = nil
    ) {
        self.repoRoot = repoRoot
        self.standaloneBundleRoot = standaloneBundleRoot
        self.bootBinPath = bootBinPath
        self.bootBinValid = bootBinValid
        self.bootBinSummary = bootBinSummary
        self.signedDriversDir = signedDriversDir
        self.signedDriverCount = signedDriverCount
        self.signedDriverNames = signedDriverNames
        self.signedInfCount = signedInfCount
        self.appleBtInfPresent = appleBtInfPresent
        self.appleBtBundlePresent = appleBtBundlePresent
        self.appleMediaMftPresent = appleMediaMftPresent
        self.appleAneBundlePresent = appleAneBundlePresent
        self.appleAgxWddmDir = appleAgxWddmDir
        self.appleAgxWddmPresent = appleAgxWddmPresent
        self.borealisUmdDir = borealisUmdDir
        self.borealisUmdFiles = borealisUmdFiles
        self.borealisVulkanIcdPresent = borealisVulkanIcdPresent
        self.vulkanIcdPresent = vulkanIcdPresent
        self.testCertPath = testCertPath
        self.driverManifestPath = driverManifestPath
        self.firmwarePackDir = firmwarePackDir
        self.firmwarePackValid = firmwarePackValid
        self.firmwarePackSummary = firmwarePackSummary
        self.bootGuardScriptPath = bootGuardScriptPath
        self.firmwareCollectorPath = firmwareCollectorPath
        self.packBootScriptPath = packBootScriptPath
        self.asiwinDiagPath = asiwinDiagPath
    }

    private enum CodingKeys: String, CodingKey {
        case repoRoot
        case standaloneBundleRoot
        case bootBinPath
        case bootBinValid
        case bootBinSummary
        case signedDriversDir
        case signedDriverCount
        case signedDriverNames
        case signedInfCount
        case appleBtInfPresent
        case appleBtBundlePresent
        case appleMediaMftPresent
        case appleAneBundlePresent
        case appleAgxWddmDir
        case appleAgxWddmPresent
        case borealisUmdDir
        case borealisUmdFiles
        case borealisVulkanIcdPresent
        case vulkanIcdPresent
        case testCertPath
        case driverManifestPath
        case firmwarePackDir
        case firmwarePackValid
        case firmwarePackSummary
        case bootGuardScriptPath
        case firmwareCollectorPath
        case packBootScriptPath
        case asiwinDiagPath
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.repoRoot = try c.decodeIfPresent(String.self, forKey: .repoRoot)
        self.standaloneBundleRoot = try c.decodeIfPresent(String.self, forKey: .standaloneBundleRoot)
        self.bootBinPath = try c.decodeIfPresent(String.self, forKey: .bootBinPath)
        self.bootBinValid = try c.decode(Bool.self, forKey: .bootBinValid)
        self.bootBinSummary = try c.decode(String.self, forKey: .bootBinSummary)
        self.signedDriversDir = try c.decodeIfPresent(String.self, forKey: .signedDriversDir)
        self.signedDriverCount = try c.decode(Int.self, forKey: .signedDriverCount)
        self.signedDriverNames = try c.decodeIfPresent([String].self, forKey: .signedDriverNames) ?? []
        self.signedInfCount = try c.decodeIfPresent(Int.self, forKey: .signedInfCount) ?? 0
        self.appleBtInfPresent = try c.decodeIfPresent(Bool.self, forKey: .appleBtInfPresent) ?? false
        self.appleBtBundlePresent = try c.decodeIfPresent(Bool.self, forKey: .appleBtBundlePresent) ?? false
        self.appleMediaMftPresent = try c.decodeIfPresent(Bool.self, forKey: .appleMediaMftPresent) ?? false
        self.appleAneBundlePresent = try c.decodeIfPresent(Bool.self, forKey: .appleAneBundlePresent) ?? false
        self.appleAgxWddmDir = try c.decodeIfPresent(String.self, forKey: .appleAgxWddmDir)
        self.appleAgxWddmPresent = try c.decodeIfPresent(Bool.self, forKey: .appleAgxWddmPresent) ?? false
        self.borealisUmdDir = try c.decodeIfPresent(String.self, forKey: .borealisUmdDir)
        self.borealisUmdFiles = try c.decodeIfPresent([String].self, forKey: .borealisUmdFiles) ?? []
        self.borealisVulkanIcdPresent = try c.decodeIfPresent(Bool.self, forKey: .borealisVulkanIcdPresent) ?? false
        self.vulkanIcdPresent = try c.decode(Bool.self, forKey: .vulkanIcdPresent)
        self.testCertPath = try c.decodeIfPresent(String.self, forKey: .testCertPath)
        self.driverManifestPath = try c.decodeIfPresent(String.self, forKey: .driverManifestPath)
        self.firmwarePackDir = try c.decodeIfPresent(String.self, forKey: .firmwarePackDir)
        self.firmwarePackValid = try c.decodeIfPresent(Bool.self, forKey: .firmwarePackValid) ?? false
        self.firmwarePackSummary = try c.decodeIfPresent(String.self, forKey: .firmwarePackSummary) ?? ""
        self.bootGuardScriptPath = try c.decodeIfPresent(String.self, forKey: .bootGuardScriptPath)
        self.firmwareCollectorPath = try c.decodeIfPresent(String.self, forKey: .firmwareCollectorPath)
        self.packBootScriptPath = try c.decodeIfPresent(String.self, forKey: .packBootScriptPath)
        self.asiwinDiagPath = try c.decodeIfPresent(String.self, forKey: .asiwinDiagPath)
    }
}

// MARK: - Formatting Helpers

public enum ByteFormat {
    public static func gib(_ bytes: UInt64) -> String {
        let val = Double(bytes) / 1_073_741_824.0
        return String(format: "%.1f ГБ", val)
    }

    public static func human(_ bytes: UInt64) -> String {
        if bytes >= 1_073_741_824 {
            return String(format: "%.2f ГБ", Double(bytes) / 1_073_741_824.0)
        } else if bytes >= 1_048_576 {
            return String(format: "%.1f МБ", Double(bytes) / 1_048_576.0)
        } else if bytes >= 1024 {
            return String(format: "%.1f КБ", Double(bytes) / 1024.0)
        }
        return "\(bytes) Б"
    }
}
