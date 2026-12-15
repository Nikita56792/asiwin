import Foundation

public enum HardwareInspector {

    // MARK: - Read-Only Subprocess Runner (Timeout Protected)

    public struct CommandOutput: Sendable {
        public let stdout: String
        public let stderr: String
        public let exitCode: Int32
        public let timedOut: Bool
    }

    public static func runReadOnlyCommand(
        _ executable: String,
        arguments: [String] = [],
        timeoutSeconds: Double = 6.0
    ) -> CommandOutput {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: executable)
        process.arguments = arguments

        let outPipe = Pipe()
        let errPipe = Pipe()
        process.standardOutput = outPipe
        process.standardError = errPipe

        final class DataBox: @unchecked Sendable {
            var data = Data()
        }
        let outBox = DataBox()
        let errBox = DataBox()

        let readGroup = DispatchGroup()
        readGroup.enter()
        DispatchQueue.global(qos: .utility).async {
            outBox.data = outPipe.fileHandleForReading.readDataToEndOfFile()
            readGroup.leave()
        }
        readGroup.enter()
        DispatchQueue.global(qos: .utility).async {
            errBox.data = errPipe.fileHandleForReading.readDataToEndOfFile()
            readGroup.leave()
        }

        let doneSemaphore = DispatchSemaphore(value: 0)
        process.terminationHandler = { _ in
            doneSemaphore.signal()
        }

        do {
            try process.run()
        } catch {
            return CommandOutput(stdout: "", stderr: error.localizedDescription, exitCode: -1, timedOut: false)
        }

        let waitResult = doneSemaphore.wait(timeout: .now() + timeoutSeconds)
        var timedOut = false
        if waitResult == .timedOut {
            timedOut = true
            if process.isRunning {
                process.terminate()
            }
            _ = doneSemaphore.wait(timeout: .now() + 1.0)
        }

        _ = readGroup.wait(timeout: .now() + 1.5)

        let stdout = String(data: outBox.data, encoding: .utf8) ?? ""
        let stderr = String(data: errBox.data, encoding: .utf8) ?? ""
        let exitCode: Int32 = timedOut ? -2 : process.terminationStatus
        return CommandOutput(stdout: stdout, stderr: stderr, exitCode: exitCode, timedOut: timedOut)
    }

    // MARK: - SoC Mapping

    public static func mapSoCProfile(modelIdentifier: String, cpuBrand: String) -> SoCProfileInfo {
        let model = modelIdentifier.trimmingCharacters(in: .whitespacesAndNewlines)
        let cpu = cpuBrand.lowercased()

        // Apple M2 Air / M2 base (t8112) — Mac14,2 is live-verified on real hardware
        if model == "Mac14,2" || model == "Mac14,15" || model == "Mac14,7" || model == "Mac14,12" ||
            (cpu.contains("apple m2") && !cpu.contains("pro") && !cpu.contains("max") && !cpu.contains("ultra")) {
            return SoCProfileInfo(
                socId: "t8112",
                marketingName: "Apple M2",
                bootBinName: "asiwin-t8112-boot.bin",
                wifiChip: "bcm4387c2",
                supported: true,
                liveVerified: model == "Mac14,2"
            )
        }

        // Apple M4 Max (t6041): Mac16,5 (16" MBP), Mac16,6 (14" MBP), Mac16,9 (Mac Studio)
        if model == "Mac16,5" || model == "Mac16,6" || model == "Mac16,9" || cpu.contains("apple m4 max") {
            return SoCProfileInfo(
                socId: "t6041",
                marketingName: "Apple M4 Max",
                bootBinName: "asiwin-t6041-boot.bin",
                wifiChip: "bcm4388c2",
                supported: true,
                liveVerified: model == "Mac16,5"
            )
        }

        // Apple M4 Pro (t6040): Mac16,7 (16" MBP), Mac16,8 (14" MBP), Mac16,11 (Mac mini)
        if model == "Mac16,7" || model == "Mac16,8" || model == "Mac16,11" || cpu.contains("apple m4 pro") {
            return SoCProfileInfo(
                socId: "t6040",
                marketingName: "Apple M4 Pro",
                bootBinName: "asiwin-t6040-boot.bin",
                wifiChip: "bcm4388c2",
                supported: true,
                liveVerified: false
            )
        }

        // Apple M4 base (t8132): Mac16,1 (14" MBP), Mac16,2/Mac16,3 (iMac 24"), Mac16,10 (Mac mini), Mac16,12/Mac16,13 (Air 13"/15")
        if model == "Mac16,1" || model == "Mac16,2" || model == "Mac16,3" || model == "Mac16,4" ||
            model == "Mac16,10" || model == "Mac16,12" || model == "Mac16,13" ||
            model.hasPrefix("Mac16,") || cpu.contains("apple m4") {
            return SoCProfileInfo(
                socId: "t8132",
                marketingName: "Apple M4",
                bootBinName: "asiwin-t8132-boot.bin",
                wifiChip: "bcm4388c2",
                supported: true,
                liveVerified: false
            )
        }

        // Apple M2 Max (t6021) / M2 Pro (t6020)
        if model == "Mac14,5" || model == "Mac14,6" || cpu.contains("apple m2 max") {
            return SoCProfileInfo(
                socId: "t6021",
                marketingName: "Apple M2 Max",
                bootBinName: "asiwin-t6021-boot.bin",
                wifiChip: "bcm4387c2",
                supported: true,
                liveVerified: false
            )
        }
        if model == "Mac14,9" || model == "Mac14,10" || cpu.contains("apple m2 pro") {
            return SoCProfileInfo(
                socId: "t6020",
                marketingName: "Apple M2 Pro",
                bootBinName: "asiwin-t6020-boot.bin",
                wifiChip: "bcm4387c2",
                supported: true,
                liveVerified: false
            )
        }

        // Apple M3 family (t8122 / t6030 / t6031)
        if cpu.contains("apple m3 max") || model == "Mac15,9" || model == "Mac15,11" {
            return SoCProfileInfo(
                socId: "t6031",
                marketingName: "Apple M3 Max",
                bootBinName: "asiwin-t6031-boot.bin",
                wifiChip: "bcm4388c2",
                supported: true,
                liveVerified: false
            )
        }
        if cpu.contains("apple m3 pro") || model == "Mac15,6" || model == "Mac15,8" || model == "Mac15,10" {
            return SoCProfileInfo(
                socId: "t6030",
                marketingName: "Apple M3 Pro",
                bootBinName: "asiwin-t6030-boot.bin",
                wifiChip: "bcm4388c2",
                supported: true,
                liveVerified: false
            )
        }
        if model.hasPrefix("Mac15,") || cpu.contains("apple m3") {
            return SoCProfileInfo(
                socId: "t8122",
                marketingName: "Apple M3",
                bootBinName: "asiwin-t8122-boot.bin",
                wifiChip: "bcm4388c2",
                supported: true,
                liveVerified: false
            )
        }

        // Apple M1 family (t8103 / t6000 / t6001)
        if cpu.contains("apple m1 max") {
            return SoCProfileInfo(
                socId: "t6001",
                marketingName: "Apple M1 Max",
                bootBinName: "asiwin-t6001-boot.bin",
                wifiChip: "bcm4387c2",
                supported: true,
                liveVerified: false
            )
        }
        if cpu.contains("apple m1 pro") {
            return SoCProfileInfo(
                socId: "t6000",
                marketingName: "Apple M1 Pro",
                bootBinName: "asiwin-t6000-boot.bin",
                wifiChip: "bcm4387c2",
                supported: true,
                liveVerified: false
            )
        }
        if model.hasPrefix("Mac13,") || model == "MacBookAir10,1" || model == "MacBookPro17,1" ||
            model == "Macmini9,1" || model.hasPrefix("iMac21,") || cpu.contains("apple m1") {
            return SoCProfileInfo(
                socId: "t8103",
                marketingName: "Apple M1",
                bootBinName: "asiwin-t8103-boot.bin",
                wifiChip: "bcm4378b1",
                supported: true,
                liveVerified: false
            )
        }

        // Generic Apple Silicon fallback
        if cpu.contains("apple m") {
            return SoCProfileInfo(
                socId: "apple-silicon",
                marketingName: cpuBrand.isEmpty ? "Apple Silicon" : cpuBrand,
                bootBinName: "asiwin-t8112-boot.bin",
                wifiChip: "bcm4388c2",
                supported: true,
                liveVerified: false
            )
        }

        return SoCProfileInfo(
            socId: "unknown",
            marketingName: cpuBrand.isEmpty ? "Unknown CPU" : cpuBrand,
            bootBinName: "asiwin-unknown-boot.bin",
            wifiChip: "unknown",
            supported: false,
            liveVerified: false
        )
    }

    // MARK: - Board Profile (Mac14,2 J413 13" & Mac14,15 J415 15") & Dynamic Guest RAM Budget

    public static func resolveBoardProfile(
        modelIdentifier: String,
        compatibleTokens: [String] = []
    ) -> MacBoardProfile {
        let model = modelIdentifier.trimmingCharacters(in: .whitespacesAndNewlines)
        let compatLower = compatibleTokens.map { $0.lowercased() }

        // 15-inch MacBook Air M2 (Mac14,15 / J415): 2880x1864 Retina, 6 speakers, tpmtfw-j415.bin, snake
        if model == "Mac14,15" || compatLower.contains(where: { $0.hasPrefix("j415") }) {
            return MacBoardProfile(
                modelIdentifier: "Mac14,15",
                boardId: "j415",
                marketingModel: "MacBook Air 15\" (M2)",
                screenWidth: 2880,
                screenHeight: 1864,
                speakerCount: 6,
                tpmtFirmwareName: "tpmtfw-j415.bin",
                defaultWlanBoardCodename: "snake",
                ispSetfileName: "isp-setfile-j415.bin",
                topFirmwareCarveoutMiB: 608
            )
        }

        // 13-inch MacBook Air M2 (Mac14,2 / J413): 2560x1664 Retina, 4 speakers, tpmtfw-j413.bin, hokkaido
        if model == "Mac14,2" || compatLower.contains(where: { $0.hasPrefix("j413") }) {
            return MacBoardProfile(
                modelIdentifier: "Mac14,2",
                boardId: "j413",
                marketingModel: "MacBook Air 13\" (M2)",
                screenWidth: 2560,
                screenHeight: 1664,
                speakerCount: 4,
                tpmtFirmwareName: "tpmtfw-j413.bin",
                defaultWlanBoardCodename: "hokkaido",
                ispSetfileName: "isp-setfile-j413.bin",
                topFirmwareCarveoutMiB: 576
            )
        }

        // 13-inch MacBook Pro M2 (Mac14,7 / J493)
        if model == "Mac14,7" || compatLower.contains(where: { $0.hasPrefix("j493") }) {
            return MacBoardProfile(
                modelIdentifier: "Mac14,7",
                boardId: "j493",
                marketingModel: "MacBook Pro 13\" (M2)",
                screenWidth: 2560,
                screenHeight: 1600,
                speakerCount: 2,
                tpmtFirmwareName: "tpmtfw-j493.bin",
                defaultWlanBoardCodename: "hokkaido",
                ispSetfileName: "isp-setfile-j493.bin",
                topFirmwareCarveoutMiB: 576
            )
        }

        // M4 family board descriptors (Mac16,1..13: T8132 / T6040 / T6041)
        let m4Profiles: [(models: [String], boardPrefixes: [String], boardId: String, marketing: String, width: Int, height: Int, speakers: Int, codename: String, carveoutMiB: UInt64)] = [
            (["Mac16,5"], ["j616c"], "j616", "MacBook Pro 16\" (M4 Max)", 3456, 2234, 6, "hostomel", 608),
            (["Mac16,7"], ["j616s", "j616"], "j616", "MacBook Pro 16\" (M4 Pro)", 3456, 2234, 6, "hostomel", 608),
            (["Mac16,6"], ["j614c"], "j614", "MacBook Pro 14\" (M4 Max)", 3024, 1964, 6, "hostomel", 608),
            (["Mac16,8"], ["j614s", "j614"], "j614", "MacBook Pro 14\" (M4 Pro)", 3024, 1964, 6, "hostomel", 608),
            (["Mac16,1"], ["j604"], "j604", "MacBook Pro 14\" (M4)", 3024, 1964, 6, "bali", 608),
            (["Mac16,9"], ["j575"], "j575", "Mac Studio (M4 Max)", 2560, 1440, 1, "kaikoura", 608),
            (["Mac16,11"], ["j773s"], "j773", "Mac mini (M4 Pro)", 2560, 1440, 1, "kahului", 608),
            (["Mac16,10"], ["j773"], "j773", "Mac mini (M4)", 2560, 1440, 1, "kahului", 608),
            (["Mac16,12"], ["j713", "j613"], "j713", "MacBook Air 13\" (M4, 2025)", 2560, 1664, 4, "bali", 576),
            (["Mac16,13"], ["j715", "j615"], "j715", "MacBook Air 15\" (M4, 2025)", 2880, 1864, 6, "kos", 608),
            (["Mac16,2"], ["j623"], "j623", "iMac 24\" 2-Port (M4)", 4480, 2520, 6, "kyiv", 608),
            (["Mac16,3"], ["j624"], "j624", "iMac 24\" 4-Port (M4)", 4480, 2520, 6, "kyiv", 608),
        ]
        if let hit = m4Profiles.first(where: { spec in
            spec.models.contains(model) ||
                spec.boardPrefixes.contains(where: { pfx in compatLower.contains(where: { $0.hasPrefix(pfx) }) })
        }) {
            return MacBoardProfile(
                modelIdentifier: model.isEmpty ? (hit.models.first ?? "Mac16,5") : model,
                boardId: hit.boardId,
                marketingModel: hit.marketing,
                screenWidth: hit.width,
                screenHeight: hit.height,
                speakerCount: hit.speakers,
                tpmtFirmwareName: "tpmtfw-\(hit.boardId).bin",
                defaultWlanBoardCodename: hit.codename,
                ispSetfileName: "isp-setfile-\(hit.boardId).bin",
                topFirmwareCarveoutMiB: hit.carveoutMiB
            )
        }

        // Fallback profile for other Apple Silicon Macs
        let fallbackModel = model.isEmpty ? "Unknown" : model
        return MacBoardProfile(
            modelIdentifier: fallbackModel,
            boardId: "generic",
            marketingModel: fallbackModel,
            screenWidth: 2560,
            screenHeight: 1664,
            speakerCount: 4,
            tpmtFirmwareName: "tpmtfw-j413.bin",
            defaultWlanBoardCodename: "hokkaido",
            ispSetfileName: "isp-setfile-j413.bin",
            topFirmwareCarveoutMiB: 608
        )
    }

    /// Computes dynamic Windows 11 ARM64 guest RAM budget for any host RAM size (8 / 16 / 24 GB and above),
    /// leaving safe room for iBoot/ADT/m1n1/EL2 heap at the bottom and TZ0/HW VRAM/shadow FB/firmware at the top,
    /// strictly aligned to 32 MiB ARM64 Stage-2 L2 blocks. NEVER hardcodes 8 GiB!
    public static func computeGuestRAMBudget(
        hostRAMBytes: UInt64,
        boardProfile: MacBoardProfile,
        isStandalone: Bool = true
    ) -> GuestRAMBudget {
        let mib: UInt64 = 1_048_576
        let blockAlignMiB: UInt64 = 32
        let dramPhysBase: UInt64 = 0x8_0000_0000

        let hostMiB = max(4096, hostRAMBytes / mib)
        let hostGiB = max(4, Int((Double(hostRAMBytes) / Double(SafetyPolicy.gibBytes)).rounded()))

        // Bottom reserve: standalone ASIBOOT0 uses 128 MiB (0x808000000); tethered proxy uses 256 MiB (0x810000000)
        let reservedBottomMiB: UInt64 = isStandalone ? 128 : 256
        // Top reserve: TZ0 (~400 MiB) + HW carveout + HW VRAM + shadow FB + tpmtfw (rounded to 32 MiB)
        let rawTopMiB = max(576, boardProfile.topFirmwareCarveoutMiB)
        let reservedTopMiB = ((rawTopMiB + blockAlignMiB - 1) / blockAlignMiB) * blockAlignMiB

        let usableMiB: UInt64
        if hostMiB > reservedBottomMiB + reservedTopMiB + blockAlignMiB {
            let rawUsable = hostMiB - reservedBottomMiB - reservedTopMiB
            usableMiB = (rawUsable / blockAlignMiB) * blockAlignMiB
        } else {
            usableMiB = 4096
        }

        let guestBase = dramPhysBase + (reservedBottomMiB * mib)
        let guestBytes = usableMiB * mib
        let guestCeiling = guestBase + guestBytes
        let guestGiB = Double(usableMiB) / 1024.0

        return GuestRAMBudget(
            hostRAMBytes: hostRAMBytes,
            hostRAMGiB: hostGiB,
            guestBaseAddress: guestBase,
            guestCeilingAddress: guestCeiling,
            guestRAMBytes: guestBytes,
            guestRAMMiB: usableMiB,
            guestRAMGiB: guestGiB,
            reservedBottomMiB: reservedBottomMiB,
            reservedTopMiB: reservedTopMiB,
            isStandalone: isStandalone
        )
    }

    // MARK: - APFS & Disk Plist Parsing

    private static let auxiliaryRoles: Set<String> = [
        "Preboot", "Recovery", "VM", "Update", "Hardware", "xART", "iSCPreboot", "Installer"
    ]

    public static func parsePrimaryAPFSContainer(
        apfsPlistData: Data,
        diskListPlistData: Data?
    ) -> DiskContainerInfo? {
        parseAllEligibleAPFSContainers(
            apfsPlistData: apfsPlistData,
            diskListPlistData: diskListPlistData
        ).first
    }

    public struct APFSResizeLimits: Equatable, Sendable {
        public let currentSize: UInt64
        public let minimumSizeNoGuard: UInt64
        public let minimumSizePreferred: UInt64
        public let maximumSize: UInt64

        /// Exact bytes of free space immediately adjacent after the APFS store that `resizeContainer <store> 0` can actually reclaim.
        public var adjacentFreeBytes: UInt64 {
            maximumSize > currentSize ? (maximumSize - currentSize) : 0
        }

        public init(
            currentSize: UInt64,
            minimumSizeNoGuard: UInt64,
            minimumSizePreferred: UInt64,
            maximumSize: UInt64
        ) {
            self.currentSize = currentSize
            self.minimumSizeNoGuard = minimumSizeNoGuard
            self.minimumSizePreferred = minimumSizePreferred
            self.maximumSize = maximumSize
        }
    }

    public static func parseAPFSResizeLimits(plistData: Data?) -> APFSResizeLimits? {
        guard let data = plistData,
              let dict = try? PropertyListSerialization.propertyList(
                  from: data,
                  options: [],
                  format: nil
              ) as? [String: Any] else {
            return nil
        }
        let current = (dict["CurrentSize"] as? NSNumber)?.uint64Value
            ?? (dict["ContainerCurrentSize"] as? NSNumber)?.uint64Value ?? 0
        let minNoGuard = (dict["MinimumSizeNoGuard"] as? NSNumber)?.uint64Value ?? 0
        let minPref = (dict["MinimumSizePreferred"] as? NSNumber)?.uint64Value ?? minNoGuard
        let maxSize = (dict["MaximumSize"] as? NSNumber)?.uint64Value ?? current
        guard current > 0 else { return nil }
        return APFSResizeLimits(
            currentSize: current,
            minimumSizeNoGuard: minNoGuard,
            minimumSizePreferred: minPref,
            maximumSize: maxSize
        )
    }

    public static func queryAPFSResizeLimits(for apfsStore: String) -> APFSResizeLimits? {
        let res = runReadOnlyCommand(
            "/usr/sbin/diskutil",
            arguments: ["apfs", "resizeContainer", apfsStore, "limits", "-plist"],
            timeoutSeconds: 8.0
        )
        guard res.exitCode == 0, let data = res.stdout.data(using: .utf8) else {
            return nil
        }
        return parseAPFSResizeLimits(plistData: data)
    }

    public static func parseAllEligibleAPFSContainers(
        apfsPlistData: Data,
        diskListPlistData: Data?,
        resizeLimitsByStore: [String: APFSResizeLimits] = [:]
    ) -> [DiskContainerInfo] {
        guard let root = try? PropertyListSerialization.propertyList(
            from: apfsPlistData,
            options: [],
            format: nil
        ) as? [String: Any],
              let containers = root["Containers"] as? [[String: Any]],
              !containers.isEmpty else {
            return []
        }

        // Parse physical disk partitions from `diskutil list -plist` to detect WIN11, ASIWIN_TMP & disk metadata
        var partitionsByDisk: [String: [[String: Any]]] = [:]
        var wholeDiskSizes: [String: UInt64] = [:]
        if let listData = diskListPlistData,
           let listRoot = try? PropertyListSerialization.propertyList(
               from: listData,
               options: [],
               format: nil
           ) as? [String: Any],
           let allDisks = listRoot["AllDisksAndPartitions"] as? [[String: Any]] {
            for entry in allDisks {
                if let dev = entry["DeviceIdentifier"] as? String {
                    if let sz = (entry["Size"] as? NSNumber)?.uint64Value {
                        wholeDiskSizes[dev] = sz
                    }
                    if let parts = entry["Partitions"] as? [[String: Any]] {
                        partitionsByDisk[dev] = parts
                    }
                }
            }
        }

        struct Candidate {
            let info: DiskContainerInfo
            let score: Int
        }

        var candidates: [Candidate] = []
        let minEligibleCeilingBytes: UInt64 = 20 * SafetyPolicy.gibBytes

        for container in containers {
            guard let containerRef = container["ContainerReference"] as? String else { continue }
            let ceiling = (container["CapacityCeiling"] as? NSNumber)?.uint64Value ?? 0
            let free = (container["CapacityFree"] as? NSNumber)?.uint64Value ?? 0
            let used = ceiling >= free ? (ceiling - free) : 0

            let designatedStore: String
            if let store = container["DesignatedPhysicalStore"] as? String, !store.isEmpty {
                designatedStore = store
            } else if let stores = container["PhysicalStores"] as? [[String: Any]],
                      let firstDev = stores.first?["DeviceIdentifier"] as? String {
                designatedStore = firstDev
            } else {
                continue
            }

            let physicalDisk = baseWholeDisk(from: designatedStore)
            let volumes = container["Volumes"] as? [[String: Any]] ?? []

            var hasSystemRole = false
            var hasDataRole = false
            var hasUserVolume = false
            var primaryVolumeName = ""
            var firstNonAuxName = ""
            var isReadOnlyRuntimeImage = false

            for vol in volumes {
                let roles = vol["Roles"] as? [String] ?? []
                let name = (vol["Name"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
                let lowerName = name.lowercased()

                if lowerName.contains("cryptex") || lowerName.contains("simulator") || lowerName.contains("iscpreboot") {
                    isReadOnlyRuntimeImage = true
                }

                if roles.contains("System") {
                    hasSystemRole = true
                    if !name.isEmpty { primaryVolumeName = name }
                }
                if roles.contains("Data") {
                    hasDataRole = true
                    if primaryVolumeName.isEmpty && !name.isEmpty { primaryVolumeName = name }
                }

                let isPureAux = !roles.isEmpty && roles.allSatisfy { auxiliaryRoles.contains($0) }
                if !isPureAux && !name.isEmpty {
                    hasUserVolume = true
                    if firstNonAuxName.isEmpty {
                        firstNonAuxName = name
                    }
                }
            }

            if primaryVolumeName.isEmpty {
                primaryVolumeName = !firstNonAuxName.isEmpty ? firstNonAuxName : "APFS Volume (\(containerRef))"
            }

            // Exclude tiny auxiliary containers (iSCPreboot, Recovery, VM-only) and read-only Cryptex/Simulator images
            if ceiling < minEligibleCeilingBytes { continue }
            if !hasSystemRole && !hasDataRole && !hasUserVolume { continue }
            if isReadOnlyRuntimeImage && !hasSystemRole { continue }

            // Detect existing WIN11 / WINESP / ASIWIN_TMP partitions AND unallocated free gap from aborted installs
            var hasWin11 = false
            var win11Part: String? = nil
            var hasStaging = false
            var stagingPart: String? = nil
            var leftoverSlices: [LeftoverPartitionSlice] = []
            var allocatedPartBytes: UInt64 = 0

            let isInternal = (physicalDisk == "disk0") || hasSystemRole

            if let parts = partitionsByDisk[physicalDisk] {
                for p in parts {
                    let rawVolName = (p["VolumeName"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
                    let volName = rawVolName.uppercased()
                    let content = (p["Content"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
                    let lowerContent = content.lowercased()
                    let devId = (p["DeviceIdentifier"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
                    let partSize = (p["Size"] as? NSNumber)?.uint64Value ?? 0
                    let mountPt = (p["MountPoint"] as? String).flatMap { $0.isEmpty ? nil : $0 }

                    allocatedPartBytes += partSize

                    // Hard-protect ASIWIN_EL2_VAULT (fTPM 2.0 / Auth NVRAM sealed partition):
                    // NEVER classify as WIN11 and NEVER list as reclaimable leftover residue!
                    let isEl2Vault = (volName == PartitionPlan.el2VaultVolumeName) ||
                        lowerContent.contains(PartitionPlan.el2VaultGptTypeGuid.lowercased()) ||
                        lowerContent.contains("asiwin_el2_vault")
                    if isEl2Vault {
                        continue
                    }

                    if volName == PartitionPlan.stagingVolumeName {
                        hasStaging = true
                        stagingPart = devId.isEmpty ? nil : devId
                    }
                    if !hasWin11 && (volName == "WIN11" || volName == "WINDOWS" || volName == "BOOTCAMP" ||
                        lowerContent.contains("microsoft basic data")) {
                        hasWin11 = true
                        win11Part = devId.isEmpty ? nil : devId
                    }

                    // Strict safety filter for reclaimable leftover AsiWin partitions:
                    // NEVER touch the APFS physical store, Apple Silicon system slices (disk0s1..3),
                    // ASIWIN_EL2_VAULT, or any APFS / EFI / Recovery / HFS / Boot partition.
                    guard !devId.isEmpty, devId != designatedStore else { continue }
                    if physicalDisk == "disk0", let sliceNum = sliceNumber(from: devId), sliceNum <= 3 {
                        continue
                    }
                    if lowerContent.contains("apfs") || lowerContent == "efi" ||
                        lowerContent.contains("recovery") || lowerContent.contains("apple_boot") ||
                        lowerContent.contains("apple_hfs") {
                        continue
                    }

                    let isExplicitAsiWin = (volName == "ASIWIN_TMP" || volName == "WINESP" || volName == "WIN11")
                    // Also recognize an unnamed Microsoft Basic Data slice on internal disk0 (created when
                    // QCOW2 raw write overwrote WIN11's FAT32 label before cancel/failure).
                    let isUnnamedInternalWinSlice = isInternal && physicalDisk == "disk0" &&
                        rawVolName.isEmpty && lowerContent.contains("microsoft basic data")

                    if isExplicitAsiWin || isUnnamedInternalWinSlice {
                        leftoverSlices.append(LeftoverPartitionSlice(
                            deviceIdentifier: devId,
                            volumeName: isExplicitAsiWin ? volName : "WIN11 (незавершённый)",
                            contentType: content.isEmpty ? "Microsoft Basic Data" : content,
                            sizeBytes: partSize,
                            mountPoint: mountPt,
                            isExplicitAsiWinLabel: isExplicitAsiWin
                        ))
                    }
                }
            }

            // Detect ONLY genuinely adjacent unallocated free space that APFS `resizeContainer <store> 0`
            // can actually reclaim!
            // - When authoritative `diskutil apfs resizeContainer <store> limits -plist` is available,
            //   use `MaximumSize - CurrentSize` strictly so non-adjacent gaps (e.g. behind Recovery or
            //   an Asahi/m1n1 stub container) NEVER trigger bogus "+8.6 GB" warnings, NEVER shortchange WIN11,
            //   and NEVER fail with Error -69519!
            // - Fall back to `wholeSize - allocatedPartBytes` ONLY in synthetic unit fixtures without limits
            //   and ONLY when explicit leftover slices were already found on the same disk.
            let limits = resizeLimitsByStore[designatedStore]
            var unallocatedGapBytes: UInt64 = 0
            if let lim = limits {
                let adj = lim.adjacentFreeBytes
                if adj >= 256 * SafetyPolicy.mibBytes {
                    unallocatedGapBytes = adj
                }
            } else if !leftoverSlices.isEmpty,
                      let wholeSize = wholeDiskSizes[physicalDisk],
                      allocatedPartBytes > 0,
                      wholeSize > allocatedPartBytes + 512 * SafetyPolicy.mibBytes {
                let rawGap = wholeSize - allocatedPartBytes
                unallocatedGapBytes = rawGap > 64 * SafetyPolicy.mibBytes
                    ? (rawGap - 64 * SafetyPolicy.mibBytes)
                    : 0
            }

            let residue: PreviousInstallResidue?
            if !leftoverSlices.isEmpty || unallocatedGapBytes >= 256 * SafetyPolicy.mibBytes {
                residue = PreviousInstallResidue(
                    physicalDisk: physicalDisk,
                    apfsPhysicalStore: designatedStore,
                    slices: leftoverSlices,
                    unallocatedFreeBytes: unallocatedGapBytes
                )
            } else {
                residue = nil
            }

            var score = 0
            if hasSystemRole { score += 1_000 }
            if hasDataRole { score += 500 }
            if physicalDisk == "disk0" { score += 300 }
            if isInternal { score += 200 }
            if ceiling > 100 * SafetyPolicy.gibBytes { score += 100 }

            let info = DiskContainerInfo(
                physicalDisk: physicalDisk,
                containerDisk: containerRef,
                apfsPhysicalStore: designatedStore,
                volumeName: primaryVolumeName,
                totalBytes: ceiling,
                usedBytes: used,
                freeBytes: free,
                isInternal: isInternal,
                hasExistingWin11: hasWin11,
                existingWin11Partition: win11Part,
                hasExistingStaging: hasStaging,
                existingStagingPartition: stagingPart,
                residue: residue,
                apfsMinShrinkBytes: limits?.minimumSizeNoGuard
            )
            candidates.append(Candidate(info: info, score: score))
        }

        return candidates.sorted { lhs, rhs in
            if lhs.score != rhs.score { return lhs.score > rhs.score }
            return lhs.info.totalBytes > rhs.info.totalBytes
        }.map(\.info)
    }

    public static func parseStagingPartition(
        diskListPlistData: Data?,
        containers: [DiskContainerInfo],
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser,
        winEspMountPoint: String = "/Volumes/WINESP"
    ) -> StagingPartitionInfo? {
        guard let listData = diskListPlistData,
              let listRoot = try? PropertyListSerialization.propertyList(
                  from: listData,
                  options: [],
                  format: nil
              ) as? [String: Any],
              let allDisks = listRoot["AllDisksAndPartitions"] as? [[String: Any]] else {
            return nil
        }

        let fm = FileManager.default
        let launchAgentPlistPath = StagingReclaimManager.launchAgentPlistURL(homeDirectory: homeDirectory).path
        let launchDaemonPlistPath = StagingReclaimManager.launchDaemonPlistPath
        let launchAgentInstalled = fm.fileExists(atPath: launchAgentPlistPath) || fm.fileExists(atPath: launchDaemonPlistPath)

        for entry in allDisks {
            guard let physicalDisk = entry["DeviceIdentifier"] as? String,
                  let parts = entry["Partitions"] as? [[String: Any]] else { continue }

            for p in parts {
                let rawVolName = (p["VolumeName"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
                guard rawVolName.uppercased() == PartitionPlan.stagingVolumeName else { continue }
                guard let devId = p["DeviceIdentifier"] as? String, !devId.isEmpty else { continue }

                let sizeBytes = (p["Size"] as? NSNumber)?.uint64Value ?? 0
                let mountPoint = (p["MountPoint"] as? String).flatMap { $0.isEmpty ? nil : $0 }
                let rawGuid = (p["DiskUUID"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines)
                let partitionGuid = rawGuid.flatMap { Phase2DeployGenerator.isValidPartitionGuid($0) ? Phase2DeployGenerator.normalizeGuid($0) : nil }

                // Resolve matching APFS physical store on the same physical disk
                let matchingContainer = containers.first(where: { $0.physicalDisk == physicalDisk })
                    ?? containers.first
                let apfsStore = matchingContainer?.apfsPhysicalStore ?? "\(physicalDisk)s2"

                // Check install state & completion markers
                let effectiveMount = mountPoint ?? "/Volumes/\(PartitionPlan.stagingVolumeName)"
                let statePath = URL(fileURLWithPath: effectiveMount)
                    .appendingPathComponent(StagingReclaimManager.installStateFileName).path
                let pendingPath = URL(fileURLWithPath: effectiveMount)
                    .appendingPathComponent(StagingReclaimManager.cleanupPendingMarkerName).path
                let deployPath = URL(fileURLWithPath: effectiveMount)
                    .appendingPathComponent(Phase2DeployGenerator.deployManifestFileName).path
                let installStatePresent = fm.fileExists(atPath: statePath) || fm.fileExists(atPath: pendingPath) || fm.fileExists(atPath: deployPath)

                // Strictly trigger reclaim ONLY on verified post-OOBE Windows health completion
                // (`ASIWIN_INSTALL_COMPLETE.json` or `WINESP:\EFI\ASIWIN\install_complete.flag`).
                // NEVER trigger prematurely on `ASIWIN_PHASE2_COMPLETE.json` (written in WinPE before OOBE!).
                let stagingCompletePath = URL(fileURLWithPath: effectiveMount)
                    .appendingPathComponent(StagingReclaimManager.completionMarkerFileName).path
                let winEspCompletePath = URL(fileURLWithPath: winEspMountPoint)
                    .appendingPathComponent(StagingReclaimManager.winEspCompletionFlagRelativePath).path

                let completionMarkerPath: String?
                if fm.fileExists(atPath: stagingCompletePath) {
                    completionMarkerPath = stagingCompletePath
                } else if fm.fileExists(atPath: winEspCompletePath) {
                    completionMarkerPath = winEspCompletePath
                } else {
                    completionMarkerPath = nil
                }

                return StagingPartitionInfo(
                    deviceIdentifier: devId,
                    physicalDisk: physicalDisk,
                    volumeName: PartitionPlan.stagingVolumeName,
                    mountPoint: mountPoint,
                    sizeBytes: sizeBytes,
                    apfsPhysicalStore: apfsStore,
                    partitionGuid: partitionGuid,
                    installStatePresent: installStatePresent,
                    completionMarkerPresent: completionMarkerPath != nil,
                    completionMarkerPath: completionMarkerPath,
                    launchAgentInstalled: launchAgentInstalled
                )
            }
        }

        return nil
    }

    public static func baseWholeDisk(from sliceIdentifier: String) -> String {
        // e.g. "disk0s2" -> "disk0", "disk12s1" -> "disk12"
        if let range = sliceIdentifier.range(of: #"^disk\d+"#, options: .regularExpression) {
            return String(sliceIdentifier[range])
        }
        return sliceIdentifier
    }

    public static func sliceNumber(from sliceIdentifier: String) -> Int? {
        guard let sRange = sliceIdentifier.range(of: #"^disk\d+s(\d+)$"#, options: .regularExpression) else {
            return nil
        }
        let token = String(sliceIdentifier[sRange])
        guard let idx = token.lastIndex(of: "s") else { return nil }
        return Int(token[token.index(after: idx)...])
    }

    public static func parseSerialNumber(fromIoreg output: String) -> String {
        for line in output.split(separator: "\n") {
            if line.contains("IOPlatformSerialNumber") {
                if let range = line.range(of: #""IOPlatformSerialNumber"\s*=\s*"([^"]+)""#, options: .regularExpression) {
                    let match = String(line[range])
                    let parts = match.split(separator: "\"", omittingEmptySubsequences: true)
                    if parts.count >= 3 {
                        return String(parts[2])
                    }
                }
            }
        }
        return "UNKNOWN"
    }

    public static func parseCompatibleTokens(fromIoreg output: String) -> [String] {
        var tokens: [String] = []
        guard let regex = try? NSRegularExpression(pattern: #""([^"]+)""#) else { return tokens }
        for rawLine in output.split(separator: "\n") {
            guard rawLine.contains("\"compatible\""), let eqIdx = rawLine.firstIndex(of: "=") else { continue }
            let rhs = String(rawLine[rawLine.index(after: eqIdx)...])
            let ns = rhs as NSString
            for match in regex.matches(in: rhs, range: NSRange(location: 0, length: ns.length)) {
                guard match.numberOfRanges >= 2 else { continue }
                let tok = ns.substring(with: match.range(at: 1))
                if !tok.isEmpty && !tokens.contains(tok) {
                    tokens.append(tok)
                }
            }
        }
        return tokens
    }

    public static func parseBatteryStatus(fromPmset output: String) -> (onACPower: Bool, batteryPercent: Int?) {
        let onAC = output.contains("AC Power")
        var percent: Int? = nil
        if let range = output.range(of: #"\b(\d{1,3})%"#, options: .regularExpression) {
            let token = output[range].dropLast()
            percent = Int(token)
        }
        return (onAC, percent)
    }

    /// Locates the QCOW2-to-RAW converter, ALWAYS preferring the zero-dependency
    /// native `asiwin-qcow2-raw` helper bundled inside `AsiWin Installer.app`
    /// so target Macs never need Homebrew or `brew install qemu`.
    public static func locateQcow2Converter(
        bundleURL: URL = Bundle.main.bundleURL,
        volumesRoot: URL = URL(fileURLWithPath: "/Volumes", isDirectory: true),
        includeSystemFallbacks: Bool = true
    ) -> String? {
        let fm = FileManager.default
        let embeddedName = "asiwin-qcow2-raw"
        var embeddedCandidates: [String] = []

        // 1. Inside explicit bundleURL (works for both live .app and unit test fixtures)
        embeddedCandidates.append(
            bundleURL
                .appendingPathComponent("Contents/Resources/helpers/\(embeddedName)")
                .standardizedFileURL.path
        )
        embeddedCandidates.append(
            bundleURL
                .appendingPathComponent("Contents/Resources/bin/\(embeddedName)")
                .standardizedFileURL.path
        )

        // 2. Inside Bundle.main.resourcePath (standard macOS .app runtime)
        if let bundleRes = Bundle.main.resourcePath {
            embeddedCandidates.append("\(bundleRes)/helpers/\(embeddedName)")
            embeddedCandidates.append("\(bundleRes)/bin/\(embeddedName)")
        }

        // 3. Standalone Samsung SSD bundle siblings (e.g. /Volumes/Samsung SSD/AsiWin-M2-Installer/...)
        for root in ImageInspector.standaloneBundleRoots(bundleURL: bundleURL, volumesRoot: volumesRoot) {
            let rootURL = URL(fileURLWithPath: root, isDirectory: true)
            embeddedCandidates.append(
                rootURL.appendingPathComponent("AsiWin Installer.app/Contents/Resources/helpers/\(embeddedName)").standardizedFileURL.path
            )
            embeddedCandidates.append(
                rootURL.appendingPathComponent("tools/\(embeddedName)").standardizedFileURL.path
            )
            embeddedCandidates.append(
                rootURL.appendingPathComponent("bin/\(embeddedName)").standardizedFileURL.path
            )
        }

        // 4. Local repo build output during development / `swift test`
        if includeSystemFallbacks {
            let cwd = fm.currentDirectoryPath
            for base in [cwd, "\(cwd)/installer"] {
                embeddedCandidates.append("\(base)/dist/AsiWin Installer.app/Contents/Resources/helpers/\(embeddedName)")
                embeddedCandidates.append("\(base)/helpers/\(embeddedName)")
            }
        }

        for path in embeddedCandidates where fm.isExecutableFile(atPath: path) {
            return path
        }

        guard includeSystemFallbacks else { return nil }
        return locateTool(named: "qemu-img", bundleURL: bundleURL, volumesRoot: volumesRoot)
    }

    public static func locateTool(
        named binary: String,
        bundleURL: URL = Bundle.main.bundleURL,
        volumesRoot: URL = URL(fileURLWithPath: "/Volumes", isDirectory: true)
    ) -> String? {
        var candidates: [String] = []
        if let bundleRes = Bundle.main.resourcePath {
            candidates.append("\(bundleRes)/helpers/\(binary)")
            candidates.append("\(bundleRes)/bin/\(binary)")
        }
        candidates.append(contentsOf: [
            "/opt/homebrew/bin/\(binary)",
            "/usr/local/bin/\(binary)",
            "/usr/bin/\(binary)"
        ])
        // Check standalone bundle sibling & mounted /Volumes/*/AsiWin-M2-Installer/ tools
        // only if the path contains no spaces (SafetyPolicy forbids whitespace in generic executables).
        for root in ImageInspector.standaloneBundleRoots(bundleURL: bundleURL, volumesRoot: volumesRoot) {
            for sub in ["bin", "tools"] {
                let candidate = URL(fileURLWithPath: root)
                    .appendingPathComponent(sub)
                    .appendingPathComponent(binary).path
                if !candidate.contains(" ") {
                    candidates.append(candidate)
                }
            }
        }

        let fm = FileManager.default
        for path in candidates where fm.isExecutableFile(atPath: path) {
            return path
        }
        let which = runReadOnlyCommand("/usr/bin/which", arguments: [binary], timeoutSeconds: 2.0)
        let trimmed = which.stdout.trimmingCharacters(in: .whitespacesAndNewlines)
        if which.exitCode == 0, !trimmed.isEmpty, fm.isExecutableFile(atPath: trimmed) {
            return trimmed
        }
        return nil
    }

    // MARK: - Full Read-Only Host Capture

    public static func captureSnapshot() -> HardwareSnapshot {
        let model = runReadOnlyCommand("/usr/sbin/sysctl", arguments: ["-n", "hw.model"])
            .stdout.trimmingCharacters(in: .whitespacesAndNewlines)
        let memStr = runReadOnlyCommand("/usr/sbin/sysctl", arguments: ["-n", "hw.memsize"])
            .stdout.trimmingCharacters(in: .whitespacesAndNewlines)
        let ramBytes = UInt64(memStr) ?? ProcessInfo.processInfo.physicalMemory
        let cpuBrand = runReadOnlyCommand("/usr/sbin/sysctl", arguments: ["-n", "machdep.cpu.brand_string"])
            .stdout.trimmingCharacters(in: .whitespacesAndNewlines)
        let arch = runReadOnlyCommand("/usr/bin/uname", arguments: ["-m"])
            .stdout.trimmingCharacters(in: .whitespacesAndNewlines)

        let ioregOut = runReadOnlyCommand("/usr/sbin/ioreg", arguments: ["-rd1", "-c", "IOPlatformExpertDevice"]).stdout
        let serial = parseSerialNumber(fromIoreg: ioregOut)

        let macOSVersion = runReadOnlyCommand("/usr/bin/sw_vers", arguments: ["-productVersion"])
            .stdout.trimmingCharacters(in: .whitespacesAndNewlines)
        let macOSBuild = runReadOnlyCommand("/usr/bin/sw_vers", arguments: ["-buildVersion"])
            .stdout.trimmingCharacters(in: .whitespacesAndNewlines)

        let resolvedModel = model.isEmpty ? "Unknown" : model
        let compatibleTokens = parseCompatibleTokens(fromIoreg: ioregOut)
        let socProfile = mapSoCProfile(
            modelIdentifier: resolvedModel,
            cpuBrand: cpuBrand
        )
        let boardProfile = resolveBoardProfile(
            modelIdentifier: resolvedModel,
            compatibleTokens: compatibleTokens
        )
        let guestRAMBudget = computeGuestRAMBudget(
            hostRAMBytes: ramBytes,
            boardProfile: boardProfile,
            isStandalone: true
        )

        let csrOut = runReadOnlyCommand("/usr/bin/csrutil", arguments: ["status"]).stdout
        let sipLine = csrOut
            .split(separator: "\n")
            .first
            .map { String($0).trimmingCharacters(in: .whitespacesAndNewlines) } ?? "unknown"

        let fdeOut = runReadOnlyCommand("/usr/bin/fdesetup", arguments: ["status"]).stdout
        let fileVaultEnabled = fdeOut.localizedCaseInsensitiveContains("FileVault is On")

        let pmsetOut = runReadOnlyCommand("/usr/bin/pmset", arguments: ["-g", "batt"]).stdout
        let (onACPower, batteryPercent) = parseBatteryStatus(fromPmset: pmsetOut)

        let tmOut = runReadOnlyCommand("/usr/bin/tmutil", arguments: ["listlocalsnapshots", "/"]).stdout
        let snapshotsCount = tmOut
            .split(separator: "\n")
            .filter { $0.contains("com.apple.TimeMachine.") || $0.contains(".local") }
            .count

        let apfsPlist = runReadOnlyCommand("/usr/sbin/diskutil", arguments: ["apfs", "list", "-plist"], timeoutSeconds: 8.0)
        let diskListPlist = runReadOnlyCommand("/usr/sbin/diskutil", arguments: ["list", "-plist"], timeoutSeconds: 8.0)
        let diskListData = diskListPlist.stdout.data(using: .utf8)

        let eligibleContainers: [DiskContainerInfo]
        if apfsPlist.exitCode == 0, let apfsData = apfsPlist.stdout.data(using: .utf8) {
            // First pass to discover eligible APFS physical stores, then query authoritative
            // `diskutil apfs resizeContainer <store> limits -plist` for each store.
            let initialPass = parseAllEligibleAPFSContainers(
                apfsPlistData: apfsData,
                diskListPlistData: diskListData
            )
            var limitsMap: [String: APFSResizeLimits] = [:]
            for c in initialPass {
                if let lim = queryAPFSResizeLimits(for: c.apfsPhysicalStore) {
                    limitsMap[c.apfsPhysicalStore] = lim
                }
            }
            eligibleContainers = parseAllEligibleAPFSContainers(
                apfsPlistData: apfsData,
                diskListPlistData: diskListData,
                resizeLimitsByStore: limitsMap
            )
        } else {
            eligibleContainers = []
        }
        let primaryContainer = eligibleContainers.first
        let detectedStaging = parseStagingPartition(
            diskListPlistData: diskListData,
            containers: eligibleContainers
        )

        let wimlibPath = locateTool(named: "wimlib-imagex")
        let qemuImgPath = locateQcow2Converter()

        return HardwareSnapshot(
            capturedAt: Date(),
            modelIdentifier: model.isEmpty ? "Unknown" : model,
            serialNumber: serial,
            cpuBrand: cpuBrand.isEmpty ? "Apple Silicon" : cpuBrand,
            architecture: arch.isEmpty ? "arm64" : arch,
            ramBytes: ramBytes,
            macOSVersion: macOSVersion.isEmpty ? "unknown" : macOSVersion,
            macOSBuild: macOSBuild.isEmpty ? "unknown" : macOSBuild,
            socProfile: socProfile,
            boardProfile: boardProfile,
            guestRAMBudget: guestRAMBudget,
            sipStatus: sipLine,
            fileVaultEnabled: fileVaultEnabled,
            onACPower: onACPower,
            batteryPercent: batteryPercent,
            localSnapshotsCount: snapshotsCount,
            primaryContainer: primaryContainer,
            eligibleContainers: eligibleContainers,
            detectedStagingPartition: detectedStaging,
            wimlibPath: wimlibPath,
            qemuImgPath: qemuImgPath
        )
    }
}
