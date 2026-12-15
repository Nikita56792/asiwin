// SPDX-License-Identifier: MIT
// Copyright (c) 2026 AsiWin Project Contributors
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

import Foundation
import Testing
@testable import AsiWinInstallerCore

@Suite("AsiWinInstallerCoreTests")
struct AsiWinInstallerCoreTests {

    private let gib: UInt64 = 1_073_741_824
    private let mib: UInt64 = 1_048_576

    private func makeContainer(totalGiB: UInt64, freeGiB: UInt64) -> DiskContainerInfo {
        let total = totalGiB * gib
        let free = freeGiB * gib
        return DiskContainerInfo(
            physicalDisk: "disk0",
            containerDisk: "disk3",
            apfsPhysicalStore: "disk0s2",
            volumeName: "Macintosh HD",
            totalBytes: total,
            usedBytes: total - free,
            freeBytes: free,
            isInternal: true
        )
    }

    // MARK: - 1. Partition Math & 25 GiB macOS Free Reserve Floor (Two-Stage Native GPT: ASIWIN_TMP + WINESP + WIN11 + AsiWin APFS Stub)

    @Test("Partition plan rejects insufficient free space (< 75.8 GiB with 8 GiB ASIWIN_TMP + 2.5 GiB AsiWin Stub)")
    func partitionPlanRejectsInsufficientSpace() {
        let tight50 = makeContainer(totalGiB: 256, freeGiB: 50)
        #expect(SafetyPolicy.maxSafeWindowsGiB(for: tight50) < 40.0)
        #expect(SafetyPolicy.computeAutoPartitionPlan(container: tight50, requestedWinGiB: nil, autoSelect: true) == nil)
        #expect(SafetyPolicy.computeAutoPartitionPlan(container: tight50, requestedWinGiB: 40.0, autoSelect: false) == nil)

        // 74 GiB free is NOT enough once 25 GiB macOS reserve + 8 GiB ASIWIN_TMP + 300 MiB WINESP + 40 GiB WIN11 + 2.5 GiB AsiWin Stub = 75.79 GiB
        let tight74 = makeContainer(totalGiB: 256, freeGiB: 74)
        #expect(SafetyPolicy.maxSafeWindowsGiB(for: tight74, stagingBytes: 8 * gib) < 40.0)
        #expect(SafetyPolicy.computeAutoPartitionPlan(container: tight74, requestedWinGiB: 40.0, autoSelect: false, stagingBytes: 8 * gib) == nil)

        // With 10 GiB staging (large ISO), 77 GiB free is NOT enough (needs 77.79 GiB), while 79 GiB IS enough
        let tight77 = makeContainer(totalGiB: 256, freeGiB: 77)
        #expect(SafetyPolicy.computeAutoPartitionPlan(container: tight77, requestedWinGiB: 40.0, autoSelect: false, stagingBytes: 10 * gib) == nil)

        let justEnough79 = makeContainer(totalGiB: 256, freeGiB: 79)
        let okPlan = SafetyPolicy.computeAutoPartitionPlan(container: justEnough79, requestedWinGiB: 40.0, autoSelect: false, stagingBytes: 10 * gib)
        #expect(okPlan != nil)
        #expect((okPlan?.macOSRemainingFreeBytes ?? 0) >= PartitionPlan.minMacOSFreeReserveBytes)
        #expect(okPlan?.stagingBytes == 10 * gib)
        #expect(okPlan?.stubOsBytes == PartitionPlan.defaultStubOsBytes)
    }

    @Test("Partition auto-select picks optimal sweet spots while keeping >= 25 GiB macOS reserve with ASIWIN_TMP + AsiWin Stub")
    func partitionAutoSelectOptimalSizing() throws {
        // Case A: maxSafe >= 90 GiB -> picks 64 GiB sweet spot + 8 GiB ASIWIN_TMP + 512 MiB WINESP + 64 MiB VAULT + 2.5 GiB AsiWin Stub
        let large = makeContainer(totalGiB: 500, freeGiB: 200)
        let planA = try #require(SafetyPolicy.computeAutoPartitionPlan(container: large, requestedWinGiB: nil, autoSelect: true))
        #expect(planA.win11Bytes == 64 * gib)
        #expect(planA.winEspBytes == 512 * mib)
        #expect(planA.el2VaultBytes == 64 * mib)
        #expect(planA.stagingBytes == 8 * gib)
        #expect(planA.stubOsBytes == PartitionPlan.defaultStubOsBytes)
        #expect(planA.stagingVolumeName == "ASIWIN_TMP")
        #expect(planA.stubOsVolumeName == "AsiWin")
        #expect(planA.macOSRemainingFreeBytes >= PartitionPlan.minMacOSFreeReserveBytes)
        #expect(planA.macOSFreeAfterReclaimBytes == planA.macOSRemainingFreeBytes + planA.stagingBytes)
        #expect(planA.isAutoSelected)

        // Case B: maxSafe in [60, 89] -> picks 55 GiB sweet spot (105 - 25 - 8 - 0.5 - 0.0625 - 2.5 = 68 GiB maxSafe)
        let medium = makeContainer(totalGiB: 256, freeGiB: 105)
        let planB = try #require(SafetyPolicy.computeAutoPartitionPlan(container: medium, requestedWinGiB: nil, autoSelect: true))
        #expect(planB.win11Bytes == 55 * gib)
        #expect(planB.stagingBytes == 8 * gib)
        #expect(planB.stubOsBytes == PartitionPlan.defaultStubOsBytes)
        #expect(planB.macOSRemainingFreeBytes >= PartitionPlan.minMacOSFreeReserveBytes)

        // Case C: maxSafe in [40, 59] -> picks floor(maxSafe) (86 - 25 - 8 - 0.5 - 0.0625 - 2.5 = 49 GiB maxSafe)
        let modest = makeContainer(totalGiB: 256, freeGiB: 86)
        let planC = try #require(SafetyPolicy.computeAutoPartitionPlan(container: modest, requestedWinGiB: nil, autoSelect: true))
        #expect(planC.win11Bytes == 49 * gib)
        #expect(planC.stagingBytes == 8 * gib)
        #expect(planC.macOSRemainingFreeBytes >= PartitionPlan.minMacOSFreeReserveBytes)

        // Verify staging auto-sizing across image types (8 GiB QCOW2, 9 GiB 5.5 GiB ISO, 11 GiB 8 GiB ISO)
        let qcowImg = WindowsImageInfo(path: "/tmp/win11-arm64-l4-installed.qcow2", fileName: "win11-arm64-l4-installed.qcow2", kind: .qcow2, fileSizeBytes: 11 * gib, isARM64Verified: true, magicSummary: "QCOW2")
        let medIso = WindowsImageInfo(path: "/tmp/win11_arm64.iso", fileName: "win11_arm64.iso", kind: .iso, fileSizeBytes: 5_500 * mib, isARM64Verified: true, magicSummary: "ISO")
        let bigIso = WindowsImageInfo(path: "/tmp/Windows11_Client_arm64.iso", fileName: "Windows11_Client_arm64.iso", kind: .iso, fileSizeBytes: 8 * gib, isARM64Verified: true, magicSummary: "ISO")
        #expect(SafetyPolicy.computeStagingPartitionBytes(for: qcowImg) == 8 * gib)
        #expect(SafetyPolicy.computeStagingPartitionBytes(for: medIso) == 9 * gib)
        #expect(SafetyPolicy.computeStagingPartitionBytes(for: bigIso) == 11 * gib)
    }

    @Test("Custom slider clamping enforces 40 GiB..1.8 TiB bounds and 25 GiB macOS free reserve floor with ASIWIN_TMP + AsiWin Stub")
    func partitionCustomSliderClampingEnforcesFloor() throws {
        let container = makeContainer(totalGiB: 256, freeGiB: 96) // maxSafe with 8 GiB staging + 512 MiB WINESP + 64 MiB VAULT + 2.5 GiB stub = floor(96 - 25 - 8 - 0.5625 - 2.5) = 59 GiB

        let tooSmall = try #require(SafetyPolicy.computeAutoPartitionPlan(container: container, requestedWinGiB: 16.0, autoSelect: false))
        #expect(tooSmall.win11Bytes == 40 * gib)
        #expect(tooSmall.macOSRemainingFreeBytes >= PartitionPlan.minMacOSFreeReserveBytes)

        let tooLarge = try #require(SafetyPolicy.computeAutoPartitionPlan(container: container, requestedWinGiB: 90.0, autoSelect: false))
        #expect(tooLarge.win11Bytes == 59 * gib)
        #expect(tooLarge.stagingBytes == 8 * gib)
        #expect(tooLarge.stubOsBytes == PartitionPlan.defaultStubOsBytes)
        #expect(tooLarge.macOSRemainingFreeBytes >= PartitionPlan.minMacOSFreeReserveBytes)
        #expect(tooLarge.targetMacOSContainerBytes + tooLarge.totalCarvedBytes == container.totalBytes)
    }

    // MARK: - 2. Command Safety Injection & Protected Path Blocking

    @Test("Command safety rejects shell metacharacters, path traversal, and protected paths")
    func commandSafetyBlocksInjectionAndProtectedPaths() {
        let badCommands: [PlannedCommand] = [
            PlannedCommand(stage: .partition, description: "semicolon", executable: "/usr/sbin/diskutil", arguments: ["list; rm -rf /"], destructive: false),
            PlannedCommand(stage: .partition, description: "pipe", executable: "/usr/sbin/diskutil", arguments: ["list", "|", "cat"], destructive: false),
            PlannedCommand(stage: .partition, description: "subshell", executable: "/bin/cp", arguments: ["$(whoami)", "/tmp/x"], destructive: true),
            PlannedCommand(stage: .partition, description: "shell wrapper", executable: "/bin/sh", arguments: ["-c", "echo hi"], destructive: false),
            PlannedCommand(stage: .injectDrivers, description: "traversal", executable: "/bin/cp", arguments: ["/tmp/a", "/Volumes/WIN11/../../etc/passwd"], destructive: true),
            PlannedCommand(stage: .partition, description: "system root", executable: "/bin/rm", arguments: ["-rf", "/System/Library"], destructive: true),
            PlannedCommand(stage: .stageBootStub, description: "preboot root", executable: "/bin/cp", arguments: ["/tmp/boot.bin", "/Preboot/boot.bin"], destructive: true),
            PlannedCommand(stage: .deployImage, description: "winram overwrite", executable: "/bin/cp", arguments: ["/tmp/x", "/Volumes/w11-dev/images/winram.img"], destructive: true),
            PlannedCommand(stage: .deployImage, description: "golden qcow2 overwrite", executable: "/bin/dd", arguments: ["if=/dev/zero", "of=/Volumes/w11-dev/images/win11-arm64-installed.qcow2"], destructive: true),
            PlannedCommand(stage: .injectDrivers, description: "source dir write", executable: "/bin/cp", arguments: ["/tmp/x", "/Users/test/Desktop/w11/source/file.c"], destructive: true),
            PlannedCommand(stage: .injectDrivers, description: "relative source write", executable: "/bin/cp", arguments: ["/tmp/x", "source/file.c"], destructive: true),
            PlannedCommand(stage: .verify, description: "relative exe", executable: "diskutil", arguments: ["list"], destructive: false)
        ]

        for bad in badCommands {
            #expect(
                !SafetyPolicy.validateCommandSafety(bad),
                "Expected SafetyPolicy to reject unsafe command: \(bad.description) -> \(bad.renderedCommandLine)"
            )
        }
    }

    @Test("All generated execution plan commands pass SafetyPolicy across ISO, WIM, QCOW2, and RAW")
    func executionPlanCommandsAllPassSafetyPolicy() throws {
        let soc = HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2")
        let container = makeContainer(totalGiB: 500, freeGiB: 200)
        let hw = HardwareSnapshot(
            modelIdentifier: "Mac14,2",
            serialNumber: "TESTSERIAL1",
            cpuBrand: "Apple M2",
            architecture: "arm64",
            ramBytes: 16 * gib,
            macOSVersion: "15.2",
            macOSBuild: "24C101",
            socProfile: soc,
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: container,
            wimlibPath: "/opt/homebrew/bin/wimlib-imagex",
            qemuImgPath: "/opt/homebrew/bin/qemu-img"
        )
        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: container, requestedWinGiB: nil, autoSelect: true))
        let assets = AssetInventory(
            repoRoot: "/tmp/repo",
            bootBinPath: "/Volumes/w11-dev/images/asiwin-t8112-boot.bin",
            bootBinValid: true,
            bootBinSummary: "ASIBOOT0 OK",
            signedDriversDir: "/Volumes/w11-dev/drivers-build/wdk-signed",
            signedDriverCount: 8,
            signedDriverNames: AssetInventory.expectedSignedDriverBundles,
            signedInfCount: 8,
            appleBtInfPresent: true,
            appleBtBundlePresent: true,
            vulkanIcdPresent: true,
            bootGuardScriptPath: "/tmp/repo/tools/wdk_build/harden_windows_update.ps1",
            firmwareCollectorPath: "/tmp/repo/bringup/m2_extract_and_stage.py"
        )
        let opts = InstallOptions()

        let images: [WindowsImageInfo] = [
            WindowsImageInfo(path: "/Volumes/w11-dev/images/Windows11_arm64.iso", fileName: "Windows11_arm64.iso", kind: .iso, fileSizeBytes: 6 * gib, isARM64Verified: true, magicSummary: "ISO-9660"),
            WindowsImageInfo(path: "/Volumes/w11-dev/images/install_arm64.wim", fileName: "install_arm64.wim", kind: .wim, fileSizeBytes: 5 * gib, isARM64Verified: true, magicSummary: "MSWIM"),
            WindowsImageInfo(path: "/Volumes/w11-dev/images/win11-arm64-installed.qcow2", fileName: "win11-arm64-installed.qcow2", kind: .qcow2, fileSizeBytes: 12 * gib, isARM64Verified: true, magicSummary: "QCOW2"),
            WindowsImageInfo(path: "/Volumes/w11-dev/images/win11-arm64-disk.img", fileName: "win11-arm64-disk.img", kind: .rawImg, fileSizeBytes: 16 * gib, isARM64Verified: true, magicSummary: "GPT")
        ]

        for img in images {
            let cmds = SafetyPolicy.buildExecutionPlan(hardware: hw, image: img, plan: plan, assets: assets, options: opts)
            #expect(cmds.count >= 12)
            #expect(cmds.contains { $0.stage == .partition && $0.arguments.contains("ASIWIN_TMP") })
            #expect(cmds.contains { $0.stage == .stageBootStub && $0.executable == "/bin/launchctl" })
            for cmd in cmds {
                #expect(
                    SafetyPolicy.validateCommandSafety(cmd),
                    "Generated command failed SafetyPolicy for \(img.kind): \(cmd.renderedCommandLine)"
                )
            }
        }
    }

    // MARK: - 3. Image Magic & ASIBOOT0 Validation

    @Test("Image magic detection (ISO CD001, WIM MSWIM, QCOW2 QFI, ASIBOOT0 header)")
    func imageMagicDetectionSyntheticFixtures() throws {
        let tmp = FileManager.default.temporaryDirectory.appendingPathComponent("asiwin-tests-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmp) }

        // Synthetic ISO with CD001 at 0x8001
        let isoURL = tmp.appendingPathComponent("Windows11_arm64_test.iso")
        var isoBytes = Data(repeating: 0, count: 0x9000)
        isoBytes.replaceSubrange(0x8001..<(0x8001 + 5), with: Data("CD001".utf8))
        try isoBytes.write(to: isoURL)
        let isoInfo = ImageInspector.inspectImage(at: isoURL)
        #expect(isoInfo.kind == .iso)
        #expect(isoInfo.isARM64Verified)
        #expect(isoInfo.sha256Prefix != nil)

        // Synthetic WIM with MSWIM\0\0\0
        let wimURL = tmp.appendingPathComponent("install_arm64.wim")
        var wimBytes = Data(repeating: 0, count: 256)
        wimBytes.replaceSubrange(0..<8, with: Data([0x4D, 0x53, 0x57, 0x49, 0x4D, 0x00, 0x00, 0x00]))
        try wimBytes.write(to: wimURL)
        let wimInfo = ImageInspector.inspectImage(at: wimURL)
        #expect(wimInfo.kind == .wim)
        #expect(wimInfo.isARM64Verified)

        // Synthetic QCOW2 with QFI\xfb + version 3
        let qcowURL = tmp.appendingPathComponent("win11-arm64-l4-installed.qcow2")
        var qcowBytes = Data(repeating: 0, count: 256)
        qcowBytes.replaceSubrange(0..<8, with: Data([0x51, 0x46, 0x49, 0xFB, 0x00, 0x00, 0x00, 0x03]))
        try qcowBytes.write(to: qcowURL)
        let qcowInfo = ImageInspector.inspectImage(at: qcowURL)
        #expect(qcowInfo.kind == .qcow2)
        #expect(qcowInfo.isARM64Verified)
        #expect(qcowInfo.isRecommended)

        // Synthetic x64 ISO must NOT pass ARM64 check
        let x64URL = tmp.appendingPathComponent("Windows11_x64.iso")
        try isoBytes.write(to: x64URL)
        let x64Info = ImageInspector.inspectImage(at: x64URL)
        #expect(x64Info.kind == .iso)
        #expect(!x64Info.isARM64Verified)

        // Synthetic ASIBOOT0 at non-zero offset (mirrors real m1n1+UEFI+ASIBOOT0 layout)
        let bootURL = tmp.appendingPathComponent("asiwin-t8112-boot.bin")
        var bootBytes = Data(repeating: 0, count: 4096)
        let off = 512
        bootBytes.replaceSubrange(off..<(off + 8), with: Data("ASIBOOT0".utf8))
        bootBytes[off + 8] = 0x01
        bootBytes[off + 9] = 0x00
        bootBytes[off + 10] = 0xA0 // 160 bytes header
        bootBytes[off + 11] = 0x00
        bootBytes.replaceSubrange((off + 20)..<(off + 25), with: Data("t8112".utf8))
        try bootBytes.write(to: bootURL)

        let validBoot = ImageInspector.validateBootBin(at: bootURL)
        #expect(validBoot.isValid)
        #expect(validBoot.magicOffset == off)
        #expect(validBoot.headerSize == 160)
        #expect(validBoot.embeddedSoC == "t8112")
        #expect(validBoot.sha256Prefix != nil)

        // Real host boot.bin check when available
        let realBootPath = "/Volumes/w11-dev/images/asiwin-t8112-boot.bin"
        if FileManager.default.fileExists(atPath: realBootPath) {
            let realCheck = ImageInspector.validateBootBin(at: URL(fileURLWithPath: realBootPath))
            #expect(realCheck.isValid)
            #expect(realCheck.embeddedSoC == "t8112")
            #expect(realCheck.headerSize == 160)
            #expect((realCheck.magicOffset ?? -1) % 16384 == 0)
        }

        // Corrupt boot bin rejected
        let badBootURL = tmp.appendingPathComponent("bad-boot.bin")
        try Data(repeating: 0xAB, count: 1024).write(to: badBootURL)
        #expect(!ImageInspector.validateBootBin(at: badBootURL).isValid)

        // WIM info parser test
        let sampleWimText = """
        Index:                  1
        Name:                   Windows 11 Home
        Architecture:           ARM64
        Total Bytes:            14234567890

        Index:                  6
        Name:                   Windows 11 Pro
        Architecture:           ARM64
        Total Bytes:            14890123456
        """
        let editions = ImageInspector.parseWimInfoText(sampleWimText)
        #expect(editions.count == 2)
        #expect(editions[0].index == 1)
        #expect(editions[1].index == 6)
        #expect(editions[1].name == "Windows 11 Pro")
        #expect(editions[1].architecture == "ARM64")
    }

    // MARK: - 4. Live macOS Read-Only HardwareInspector Smoke Test

    @Test("Live macOS read-only HardwareInspector smoke test")
    func hardwareInspectorLiveReadOnlySmoke() throws {
        let snapshot = HardwareInspector.captureSnapshot()

        #expect(snapshot.architecture == "arm64")
        #expect(!snapshot.modelIdentifier.isEmpty)
        #expect(!snapshot.serialNumber.isEmpty)
        #expect(snapshot.ramBytes > 4 * gib)
        #expect(snapshot.socProfile.supported)

        let container = try #require(snapshot.primaryContainer, "Expected real internal APFS container to be parsed")
        #expect(container.apfsPhysicalStore.hasPrefix("disk"))
        #expect(container.containerDisk.hasPrefix("disk"))
        #expect(container.totalBytes > 50 * gib)
        #expect(container.freeBytes <= container.totalBytes)

        let m2Air = HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2")
        #expect(m2Air.socId == "t8112")
        #expect(m2Air.liveVerified)

        let m4Max = HardwareInspector.mapSoCProfile(modelIdentifier: "Mac16,5", cpuBrand: "Apple M4 Max")
        #expect(m4Max.socId == "t6041")
        #expect(m4Max.supported)
    }

    // MARK: - 5. End-to-End 6-Stage Dry-Run Pipeline & Trace Bundle Export

    @MainActor
    @Test("End-to-end 6-stage Dry-Run pipeline execution and JSON/LOG trace export")
    func endToEndDryRunPipelineAndTraceExport() async throws {
        let tmp = FileManager.default.temporaryDirectory.appendingPathComponent("asiwin-e2e-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmp) }

        let isoURL = tmp.appendingPathComponent("Windows11_Client_arm64_e2e.iso")
        var isoBytes = Data(repeating: 0, count: 0x9000)
        isoBytes.replaceSubrange(0x8001..<(0x8001 + 5), with: Data("CD001".utf8))
        try isoBytes.write(to: isoURL)

        let bootURL = tmp.appendingPathComponent("asiwin-t8112-boot.bin")
        var bootBytes = Data(repeating: 0, count: 1024)
        bootBytes.replaceSubrange(0..<8, with: Data("ASIBOOT0".utf8))
        bootBytes[8] = 1
        bootBytes[10] = 0xA0
        bootBytes.replaceSubrange(20..<25, with: Data("t8112".utf8))
        try bootBytes.write(to: bootURL)

        let controller = InstallerController()
        controller.dryRunStepDelayMs = 5
        controller.hardware = HardwareSnapshot(
            modelIdentifier: "Mac14,2",
            serialNumber: "C02EXAMPLE",
            cpuBrand: "Apple M2",
            architecture: "arm64",
            ramBytes: 16 * gib,
            macOSVersion: "15.2",
            macOSBuild: "24C101",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 95,
            localSnapshotsCount: 0,
            primaryContainer: makeContainer(totalGiB: 500, freeGiB: 200),
            wimlibPath: "/opt/homebrew/bin/wimlib-imagex",
            qemuImgPath: "/opt/homebrew/bin/qemu-img"
        )
        controller.assets = AssetInventory(
            repoRoot: tmp.path,
            bootBinPath: bootURL.path,
            bootBinValid: true,
            bootBinSummary: ImageInspector.validateBootBin(at: bootURL).summary,
            signedDriversDir: tmp.path,
            signedDriverCount: 8,
            signedDriverNames: AssetInventory.expectedSignedDriverBundles,
            signedInfCount: 8,
            appleBtInfPresent: true,
            appleBtBundlePresent: true,
            vulkanIcdPresent: true,
            bootGuardScriptPath: nil,
            firmwareCollectorPath: nil
        )
        await controller.selectImage(url: isoURL)
        controller.autoSelectOptimalPartition()

        #expect(controller.canStartInstall)
        #expect(!controller.hasPreflightBlockers)
        #expect(controller.options.mode == .dryRun)
        #expect(!controller.recoveryBootCommand.isEmpty)
        #expect(!controller.rollbackGuidance.isEmpty)

        await controller.startInstallation()

        #expect(controller.installFinished)
        #expect(controller.installSucceeded)
        #expect(!controller.isInstalling)
        #expect(abs(controller.overallProgress - 1.0) < 0.001)
        #expect(controller.stageStates.count == 6)
        for st in controller.stageStates {
            #expect(st.status == .succeeded, "Stage \(st.stage.rawValue) did not succeed")
        }

        try await Task.sleep(nanoseconds: 50_000_000)
        #expect(controller.traceEntries.count > 10)
        #expect(controller.traceEntries.contains { $0.level == .cmd && $0.message.contains("[DRY-RUN]") })
        #expect(controller.traceEntries.contains { $0.level == .assert })

        let jsonURL = try #require(controller.exportTraceBundle(to: tmp))
        let logURL = jsonURL.deletingPathExtension().appendingPathExtension("log")

        #expect(FileManager.default.fileExists(atPath: jsonURL.path))
        #expect(FileManager.default.fileExists(atPath: logURL.path))

        let jsonData = try Data(contentsOf: jsonURL)
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        let decoded = try decoder.decode(TraceBundleSnapshot.self, from: jsonData)
        #expect(decoded.hardware?.modelIdentifier == "Mac14,2")
        #expect(decoded.stageStates.count == 6)
        #expect(decoded.entries.count > 10)

        let logText = try String(contentsOf: logURL, encoding: .utf8)
        #expect(logText.contains("AsiWin Installer Trace Report"))
        #expect(logText.contains("kmutil configure-boot"))
        #expect(logText.contains("diskutil apfs resizeContainer"))
    }

    // MARK: - 6. DevTelemetryBridge USB-C / Loopback HTTP+JSON & NDJSON Telemetry

    @MainActor
    @Test("DevTelemetryBridge serves health, status, plan, events, enforces LIVE confirmation, and writes NDJSON")
    func devTelemetryBridgeEndpointsControlAndNDJSON() async throws {
        let tmp = FileManager.default.temporaryDirectory.appendingPathComponent("asiwin-bridge-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmp) }

        let isoURL = tmp.appendingPathComponent("Windows11_Client_arm64_bridge.iso")
        var isoBytes = Data(repeating: 0, count: 0x9000)
        isoBytes.replaceSubrange(0x8001..<(0x8001 + 5), with: Data("CD001".utf8))
        try isoBytes.write(to: isoURL)

        let bootURL = tmp.appendingPathComponent("asiwin-t8112-boot.bin")
        var bootBytes = Data(repeating: 0, count: 1024)
        bootBytes.replaceSubrange(0..<8, with: Data("ASIBOOT0".utf8))
        bootBytes[8] = 1
        bootBytes[10] = 0xA0
        bootBytes.replaceSubrange(20..<25, with: Data("t8112".utf8))
        try bootBytes.write(to: bootURL)

        let controller = InstallerController(autoStartTelemetryBridge: false)
        controller.dryRunStepDelayMs = 5
        controller.hardware = HardwareSnapshot(
            modelIdentifier: "Mac14,2",
            serialNumber: "BRIDGE001",
            cpuBrand: "Apple M2",
            architecture: "arm64",
            ramBytes: 16 * gib,
            macOSVersion: "15.2",
            macOSBuild: "24C101",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 90,
            localSnapshotsCount: 0,
            primaryContainer: makeContainer(totalGiB: 500, freeGiB: 200),
            wimlibPath: "/opt/homebrew/bin/wimlib-imagex",
            qemuImgPath: "/opt/homebrew/bin/qemu-img"
        )
        controller.assets = AssetInventory(
            repoRoot: tmp.path,
            bootBinPath: bootURL.path,
            bootBinValid: true,
            bootBinSummary: ImageInspector.validateBootBin(at: bootURL).summary,
            signedDriversDir: tmp.path,
            signedDriverCount: 8,
            signedDriverNames: AssetInventory.expectedSignedDriverBundles,
            signedInfCount: 8,
            appleBtInfPresent: true,
            appleBtBundlePresent: true,
            vulkanIcdPresent: true,
            bootGuardScriptPath: nil,
            firmwareCollectorPath: nil
        )

        let bridge = DevTelemetryBridge(
            controller: controller,
            preferredPort: 0,
            enableBonjour: false,
            logsDirectory: tmp
        )
        controller.attachTelemetryBridge(bridge)
        bridge.start()
        defer { bridge.stop() }

        // Wait up to 3s for ephemeral port to bind
        var boundPort: UInt16 = 0
        for _ in 0..<150 {
            if let p = bridge.boundPort, p > 0 {
                boundPort = p
                break
            }
            try await Task.sleep(nanoseconds: 20_000_000)
        }
        #expect(boundPort > 0, "DevTelemetryBridge failed to bind an ephemeral port")
        #expect(bridge.isRunning)

        // Select image to generate trace entries and planned commands
        await controller.selectImage(url: isoURL)
        bridge.flushNDJSON()

        // Verify bridge-endpoint.json exists with 0600 permissions
        let metaURL = bridge.endpointMetadataURL
        #expect(FileManager.default.fileExists(atPath: metaURL.path))
        let attrs = try FileManager.default.attributesOfItem(atPath: metaURL.path)
        let perms = (attrs[.posixPermissions] as? NSNumber)?.intValue
        #expect(perms == 0o600)

        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        let meta = try decoder.decode(BridgeEndpointMetadata.self, from: try Data(contentsOf: metaURL))
        #expect(meta.port == boundPort)
        #expect(meta.token == bridge.sessionToken)
        #expect(meta.token.count == 32)
        #expect(meta.bonjourType == "_asiwin-dev._tcp")

        let baseURL = URL(string: "http://127.0.0.1:\(boundPort)")!
        let session = URLSession(configuration: .ephemeral)
        defer { session.invalidateAndCancel() }

        // 1. GET /health
        let (healthData, healthResp) = try await session.data(from: baseURL.appendingPathComponent("health"))
        #expect((healthResp as? HTTPURLResponse)?.statusCode == 200)
        let health = try decoder.decode(BridgeHealthResponse.self, from: healthData)
        #expect(health.ok)
        #expect(health.app == "AsiWinInstaller")
        #expect(health.model == "Mac14,2")
        #expect(health.port == boundPort)
        #expect(health.token == bridge.sessionToken)

        // 2. POST /cmd auto_partition
        var autoReq = URLRequest(url: baseURL.appendingPathComponent("cmd"))
        autoReq.httpMethod = "POST"
        autoReq.setValue("application/json", forHTTPHeaderField: "Content-Type")
        autoReq.setValue(bridge.sessionToken, forHTTPHeaderField: "X-AsiWin-Token")
        autoReq.httpBody = Data("{\"action\":\"auto_partition\"}".utf8)
        let (autoData, autoResp) = try await session.data(for: autoReq)
        #expect((autoResp as? HTTPURLResponse)?.statusCode == 200)
        let autoDecoded = try decoder.decode(BridgeCommandResponse.self, from: autoData)
        #expect(autoDecoded.ok)
        #expect(autoDecoded.windowsSizeGiB == 64.0)

        // 3. POST /cmd set_flags
        var flagsReq = URLRequest(url: baseURL.appendingPathComponent("cmd"))
        flagsReq.httpMethod = "POST"
        flagsReq.setValue("application/json", forHTTPHeaderField: "Content-Type")
        flagsReq.httpBody = Data("{\"action\":\"set_flags\",\"enablePowerMMIO\":true,\"enableHardwareTSO\":true}".utf8)
        let (flagsData, flagsResp) = try await session.data(for: flagsReq)
        #expect((flagsResp as? HTTPURLResponse)?.statusCode == 200)
        let flagsDecoded = try decoder.decode(BridgeCommandResponse.self, from: flagsData)
        #expect(flagsDecoded.ok)
        #expect(flagsDecoded.el2FlagsHex == "0x0000000793cf13ff") // canonical gaming_wx (0x0000000793cf13bf) | TSO (1<<6 = 0x40)

        // 4. GET /status
        let (statusData, statusResp) = try await session.data(from: baseURL.appendingPathComponent("status"))
        #expect((statusResp as? HTTPURLResponse)?.statusCode == 200)
        let status = try decoder.decode(BridgeStatusSnapshot.self, from: statusData)
        #expect(status.hardware?.modelIdentifier == "Mac14,2")
        #expect(status.selectedImage?.fileName == "Windows11_Client_arm64_bridge.iso")
        #expect(status.el2FlagsHex == "0x0000000793cf13ff")
        #expect(status.winFlagsHex == "0x0000000793cf13ff")
        #expect(status.partitionPlan?.win11Bytes == 64 * gib)
        #expect(status.stageStates.count == 6)
        #expect(status.traceCount > 0)

        // 5. GET /plan
        let (planData, planResp) = try await session.data(from: baseURL.appendingPathComponent("plan"))
        #expect((planResp as? HTTPURLResponse)?.statusCode == 200)
        let planDTOs = try decoder.decode([BridgePlannedCommandDTO].self, from: planData)
        #expect(planDTOs.count >= 8)
        #expect(planDTOs.allSatisfy { !$0.renderedCommandLine.isEmpty })

        // 6. Switch to LIVE mode & verify POST /cmd start WITHOUT confirm == "INSTALL WIN11" is REJECTED
        var liveModeReq = URLRequest(url: baseURL.appendingPathComponent("cmd"))
        liveModeReq.httpMethod = "POST"
        liveModeReq.setValue("application/json", forHTTPHeaderField: "Content-Type")
        liveModeReq.httpBody = Data("{\"action\":\"set_mode\",\"mode\":\"LIVE\"}".utf8)
        let (_, liveModeResp) = try await session.data(for: liveModeReq)
        #expect((liveModeResp as? HTTPURLResponse)?.statusCode == 200)
        #expect(controller.options.mode == .live)

        var badStartReq = URLRequest(url: baseURL.appendingPathComponent("cmd"))
        badStartReq.httpMethod = "POST"
        badStartReq.setValue("application/json", forHTTPHeaderField: "Content-Type")
        badStartReq.httpBody = Data("{\"action\":\"start\",\"confirm\":\"WRONG\"}".utf8)
        let (badStartData, badStartResp) = try await session.data(for: badStartReq)
        #expect((badStartResp as? HTTPURLResponse)?.statusCode == 400)
        let badStartDecoded = try decoder.decode(BridgeCommandResponse.self, from: badStartData)
        #expect(!badStartDecoded.ok)
        #expect(badStartDecoded.started == false)
        #expect(!controller.isInstalling)

        // Also reject missing confirm field completely
        var noConfirmReq = URLRequest(url: baseURL.appendingPathComponent("cmd"))
        noConfirmReq.httpMethod = "POST"
        noConfirmReq.setValue("application/json", forHTTPHeaderField: "Content-Type")
        noConfirmReq.httpBody = Data("{\"action\":\"start\"}".utf8)
        let (_, noConfirmResp) = try await session.data(for: noConfirmReq)
        #expect((noConfirmResp as? HTTPURLResponse)?.statusCode == 400)
        #expect(!controller.isInstalling)

        // 7. POST /cmd export_trace to temp dir
        var exportReq = URLRequest(url: baseURL.appendingPathComponent("cmd"))
        exportReq.httpMethod = "POST"
        exportReq.setValue("application/json", forHTTPHeaderField: "Content-Type")
        let exportPayload = try JSONSerialization.data(withJSONObject: ["action": "export_trace", "directory": tmp.path])
        exportReq.httpBody = exportPayload
        let (exportData, exportResp) = try await session.data(for: exportReq)
        #expect((exportResp as? HTTPURLResponse)?.statusCode == 200)
        let exportDecoded = try decoder.decode(BridgeCommandResponse.self, from: exportData)
        #expect(exportDecoded.ok)
        let exportedPath = try #require(exportDecoded.exportedPath)
        #expect(FileManager.default.fileExists(atPath: exportedPath))

        // 8. GET /events?since=0 and incremental polling
        let (eventsData, eventsResp) = try await session.data(from: URL(string: "http://127.0.0.1:\(boundPort)/events?since=0")!)
        #expect((eventsResp as? HTTPURLResponse)?.statusCode == 200)
        let events = try decoder.decode(BridgeEventsResponse.self, from: eventsData)
        #expect(events.entries.count > 0)
        #expect(events.nextIndex == events.entries.count)

        let (eventsEmptyData, eventsEmptyResp) = try await session.data(from: URL(string: "http://127.0.0.1:\(boundPort)/events?since=\(events.nextIndex)")!)
        #expect((eventsEmptyResp as? HTTPURLResponse)?.statusCode == 200)
        let eventsEmpty = try decoder.decode(BridgeEventsResponse.self, from: eventsEmptyData)
        #expect(eventsEmpty.entries.isEmpty)
        #expect(eventsEmpty.nextIndex == events.nextIndex)

        // 9. Verify live-telemetry.ndjson file creation and valid single-line JSON entries
        bridge.flushNDJSON()
        let ndjsonURL = bridge.ndjsonFileURL
        #expect(FileManager.default.fileExists(atPath: ndjsonURL.path))
        let ndjsonText = try String(contentsOf: ndjsonURL, encoding: .utf8)
        let ndjsonLines = ndjsonText.split(separator: "\n", omittingEmptySubsequences: true)
        #expect(ndjsonLines.count >= events.entries.count)
        for line in ndjsonLines {
            let entry = try decoder.decode(TraceEntry.self, from: Data(line.utf8))
            #expect(!entry.message.isEmpty)
        }
    }

    // MARK: - 7. Multi-Volume Selector & Image Auto-Discovery (.qcow2, .iso, winram-l4-signed.img)

    @MainActor
    @Test("Volume selector parses eligible APFS containers, filters auxiliary containers, and switches target volume")
    func volumeSelectorAndMultiContainerParsing() throws {
        let apfsPlist: [String: Any] = [
            "Containers": [
                // Tiny iSCPreboot container — MUST be excluded
                [
                    "ContainerReference": "disk1",
                    "CapacityCeiling": NSNumber(value: 524 * mib),
                    "CapacityFree": NSNumber(value: 400 * mib),
                    "DesignatedPhysicalStore": "disk0s1",
                    "Volumes": [["Name": "iSCPreboot", "Roles": ["Preboot"]]]
                ],
                // Primary internal Macintosh HD
                [
                    "ContainerReference": "disk3",
                    "CapacityCeiling": NSNumber(value: 500 * gib),
                    "CapacityFree": NSNumber(value: 140 * gib),
                    "DesignatedPhysicalStore": "disk0s2",
                    "Volumes": [
                        ["Name": "Macintosh HD", "Roles": ["System"]],
                        ["Name": "Data", "Roles": ["Data"]]
                    ]
                ],
                // Secondary eligible APFS volume (e.g. external SSD)
                [
                    "ContainerReference": "disk7",
                    "CapacityCeiling": NSNumber(value: 250 * gib),
                    "CapacityFree": NSNumber(value: 210 * gib),
                    "DesignatedPhysicalStore": "disk6s2",
                    "Volumes": [
                        ["Name": "ExternalWinSSD", "Roles": []]
                    ]
                ],
                // Simulator runtime image — MUST be excluded
                [
                    "ContainerReference": "disk11",
                    "CapacityCeiling": NSNumber(value: 25 * gib),
                    "CapacityFree": NSNumber(value: 5 * gib),
                    "DesignatedPhysicalStore": "disk10s1",
                    "Volumes": [
                        ["Name": "iOS 26 Simulator", "Roles": []]
                    ]
                ]
            ]
        ]

        let diskListPlist: [String: Any] = [
            "AllDisksAndPartitions": [
                [
                    "DeviceIdentifier": "disk0",
                    "Size": NSNumber(value: 512 * gib),
                    "Partitions": [
                        ["DeviceIdentifier": "disk0s2", "VolumeName": "Macintosh HD", "Content": "Apple_APFS", "Size": NSNumber(value: 500 * gib)]
                    ]
                ],
                [
                    "DeviceIdentifier": "disk6",
                    "Size": NSNumber(value: 250 * gib),
                    "Partitions": [
                        ["DeviceIdentifier": "disk6s2", "VolumeName": "ExternalWinSSD", "Content": "Apple_APFS", "Size": NSNumber(value: 250 * gib)]
                    ]
                ]
            ]
        ]

        let apfsData = try PropertyListSerialization.data(fromPropertyList: apfsPlist, format: .xml, options: 0)
        let listData = try PropertyListSerialization.data(fromPropertyList: diskListPlist, format: .xml, options: 0)

        let containers = HardwareInspector.parseAllEligibleAPFSContainers(apfsPlistData: apfsData, diskListPlistData: listData)
        #expect(containers.count == 2)
        #expect(containers[0].volumeName == "Macintosh HD")
        #expect(containers[0].isInternal)
        #expect(containers[1].volumeName == "ExternalWinSSD")
        #expect(!containers[1].isInternal)

        // Controller defaults to primary Macintosh HD, then switches cleanly to ExternalWinSSD
        let controller = InstallerController(autoStartTelemetryBridge: false)
        controller.hardware = HardwareSnapshot(
            modelIdentifier: "Mac14,2",
            serialNumber: "VOLTEST",
            cpuBrand: "Apple M2",
            architecture: "arm64",
            ramBytes: 16 * gib,
            macOSVersion: "15.2",
            macOSBuild: "24C101",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: containers[0],
            eligibleContainers: containers,
            wimlibPath: "/opt/homebrew/bin/wimlib-imagex",
            qemuImgPath: "/opt/homebrew/bin/qemu-img"
        )
        controller.autoSelectOptimalPartition()
        #expect(controller.selectedContainer?.volumeName == "Macintosh HD")
        #expect(controller.partitionPlan?.apfsPhysicalStore == "disk0s2")

        controller.selectTargetContainer(containers[1])
        #expect(controller.selectedContainer?.volumeName == "ExternalWinSSD")
        #expect(controller.partitionPlan?.apfsPhysicalStore == "disk6s2")
        #expect(controller.partitionPlan?.targetVolumeName == "ExternalWinSSD")
        #expect(controller.plannedCommands.contains { $0.arguments.contains("disk6s2") })
    }

    @Test("Image selector inspects and auto-detects win11-arm64-l4-installed.qcow2, winram-l4-signed.img, and ARM64 ISO")
    func imageSelectorAutoDetectsAllSupportedFormats() throws {
        let tmp = FileManager.default.temporaryDirectory.appendingPathComponent("asiwin-img-disc-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmp) }

        // Inspect synthetic winram-l4-signed.img (GPT EFI PART at 0x200)
        let winramSignedURL = tmp.appendingPathComponent("winram-l4-signed.img")
        var imgBytes = Data(repeating: 0, count: 4096)
        imgBytes[0x1FE] = 0x55
        imgBytes[0x1FF] = 0xAA
        imgBytes.replaceSubrange(0x200..<0x208, with: Data("EFI PART".utf8))
        try imgBytes.write(to: winramSignedURL)

        let signedInfo = ImageInspector.inspectImage(at: winramSignedURL)
        #expect(signedInfo.kind == .rawImg)
        #expect(signedInfo.isARM64Verified)

        // When /Volumes/w11-dev/images is mounted on this Mac, verify all 3 target images are auto-discovered and winram.img is excluded
        if FileManager.default.fileExists(atPath: "/Volumes/w11-dev/images/win11-arm64-l4-installed.qcow2") {
            let discovered = ImageInspector.discoverImages()
            let names = Set(discovered.map(\.fileName))
            #expect(names.contains("win11-arm64-l4-installed.qcow2"))
            #expect(names.contains("winram-l4-signed.img"))
            #expect(discovered.contains { $0.kind == .iso && $0.isARM64Verified })
            #expect(!names.contains("winram.img"))
            #expect(!names.contains("autounattend.iso"))
        }
    }

    // MARK: - 8. ASIWIN_TMP Detection, Reclaim Planning & SafetyPolicy Protection

    @MainActor
    @Test("ASIWIN_TMP detection, reclaim command planning, SafetyPolicy rejection of protected partitions, and Dry-Run reclaim")
    func stagingPartitionDetectionReclaimAndSafetyPolicy() async throws {
        let tmp = FileManager.default.temporaryDirectory.appendingPathComponent("asiwin-reclaim-test-\(UUID().uuidString)")
        let fakeStagingMount = tmp.appendingPathComponent("ASIWIN_TMP", isDirectory: true)
        let fakeWinEspMount = tmp.appendingPathComponent("WINESP", isDirectory: true)
        let fakeHome = tmp.appendingPathComponent("Home", isDirectory: true)
        try FileManager.default.createDirectory(at: fakeStagingMount, withIntermediateDirectories: true)
        try FileManager.default.createDirectory(at: fakeWinEspMount, withIntermediateDirectories: true)
        try FileManager.default.createDirectory(at: fakeHome, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmp) }

        // Write install state + completion marker on fake ASIWIN_TMP mount
        try Data("{\"cleanupPending\":true}".utf8).write(to: fakeStagingMount.appendingPathComponent("ASIWIN_INSTALL_STATE.json"))
        try Data("{\"status\":\"installed\"}".utf8).write(to: fakeStagingMount.appendingPathComponent("ASIWIN_INSTALL_COMPLETE.json"))

        // Create fake LaunchAgent plist so launchAgentInstalled == true
        let plistURL = StagingReclaimManager.launchAgentPlistURL(homeDirectory: fakeHome)
        try FileManager.default.createDirectory(at: plistURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("<plist/>".utf8).write(to: plistURL)

        let diskListPlist: [String: Any] = [
            "AllDisksAndPartitions": [
                [
                    "DeviceIdentifier": "disk0",
                    "Partitions": [
                        ["DeviceIdentifier": "disk0s2", "VolumeName": "Macintosh HD", "Content": "Apple_APFS", "Size": NSNumber(value: 400 * gib)],
                        ["DeviceIdentifier": "disk0s4", "VolumeName": "WINESP", "Content": "EFI", "Size": NSNumber(value: 300 * mib)],
                        ["DeviceIdentifier": "disk0s5", "VolumeName": "WIN11", "Content": "Microsoft Basic Data", "Size": NSNumber(value: 64 * gib)],
                        [
                            "DeviceIdentifier": "disk0s6",
                            "VolumeName": "ASIWIN_TMP",
                            "Content": "Microsoft Basic Data",
                            "MountPoint": fakeStagingMount.path,
                            "Size": NSNumber(value: 4 * gib)
                        ]
                    ]
                ]
            ]
        ]
        let listData = try PropertyListSerialization.data(fromPropertyList: diskListPlist, format: .xml, options: 0)
        let containers = [makeContainer(totalGiB: 400, freeGiB: 100)]

        let detected = try #require(
            HardwareInspector.parseStagingPartition(
                diskListPlistData: listData,
                containers: containers,
                homeDirectory: fakeHome,
                winEspMountPoint: fakeWinEspMount.path
            )
        )
        #expect(detected.deviceIdentifier == "disk0s6")
        #expect(detected.volumeName == "ASIWIN_TMP")
        #expect(detected.apfsPhysicalStore == "disk0s2")
        #expect(detected.installStatePresent)
        #expect(detected.completionMarkerPresent)
        #expect(detected.launchAgentInstalled)

        // All planned reclaim commands MUST pass validateReclaimCommandSafety
        let reclaimCmds = SafetyPolicy.buildReclaimPlan(staging: detected, homeDirectory: fakeHome)
        #expect(reclaimCmds.count == 5)
        for cmd in reclaimCmds {
            #expect(
                SafetyPolicy.validateReclaimCommandSafety(cmd, staging: detected),
                "Expected valid reclaim command to pass SafetyPolicy: \(cmd.renderedCommandLine)"
            )
        }

        // SafetyPolicy MUST REJECT any reclaim targeting WIN11, WINESP, macOS container, whole disk, or unrelated files
        let badReclaimCommands: [PlannedCommand] = [
            // Targeting WIN11 partition (disk0s5) instead of ASIWIN_TMP (disk0s6)
            PlannedCommand(stage: .partition, description: "erase WIN11 slice", executable: "/usr/sbin/diskutil", arguments: ["eraseVolume", "free", "none", "disk0s5"], requiresRoot: true, destructive: true),
            // Targeting WINESP partition (disk0s4)
            PlannedCommand(stage: .partition, description: "erase WINESP slice", executable: "/usr/sbin/diskutil", arguments: ["eraseVolume", "free", "none", "disk0s4"], requiresRoot: true, destructive: true),
            // Targeting macOS APFS physical store (disk0s2)
            PlannedCommand(stage: .partition, description: "erase macOS APFS store", executable: "/usr/sbin/diskutil", arguments: ["eraseVolume", "free", "none", "disk0s2"], requiresRoot: true, destructive: true),
            // Targeting by protected volume names
            PlannedCommand(stage: .partition, description: "erase Macintosh HD", executable: "/usr/sbin/diskutil", arguments: ["eraseVolume", "free", "none", "Macintosh HD"], requiresRoot: true, destructive: true),
            PlannedCommand(stage: .partition, description: "erase WIN11 by name", executable: "/usr/sbin/diskutil", arguments: ["eraseVolume", "free", "none", "WIN11"], requiresRoot: true, destructive: true),
            PlannedCommand(stage: .partition, description: "erase WINESP by name", executable: "/usr/sbin/diskutil", arguments: ["eraseVolume", "free", "none", "WINESP"], requiresRoot: true, destructive: true),
            // Whole disk erase or APFS deleteContainer
            PlannedCommand(stage: .partition, description: "eraseDisk disk0", executable: "/usr/sbin/diskutil", arguments: ["eraseDisk", "APFS", "X", "disk0"], requiresRoot: true, destructive: true),
            PlannedCommand(stage: .partition, description: "deleteContainer", executable: "/usr/sbin/diskutil", arguments: ["apfs", "deleteContainer", "disk3"], requiresRoot: true, destructive: true),
            // Shrinking APFS instead of expanding with "0"
            PlannedCommand(stage: .partition, description: "non-zero resize", executable: "/usr/sbin/diskutil", arguments: ["apfs", "resizeContainer", "disk0s2", "100G"], requiresRoot: true, destructive: true),
            // Removing arbitrary file instead of LaunchAgent plist
            PlannedCommand(stage: .verify, description: "rm arbitrary", executable: "/bin/rm", arguments: ["-f", "/Users/test/important.txt"], requiresRoot: false, destructive: true)
        ]

        for bad in badReclaimCommands {
            #expect(
                !SafetyPolicy.validateReclaimCommandSafety(bad, staging: detected),
                "SafetyPolicy MUST reject dangerous reclaim command: \(bad.description) -> \(bad.renderedCommandLine)"
            )
        }

        // Also reject if StagingPartitionInfo itself tries to spoof WIN11, WINESP, or APFS store
        let spoofedWin11 = StagingPartitionInfo(deviceIdentifier: "disk0s5", physicalDisk: "disk0", volumeName: "WIN11", sizeBytes: 64 * gib, apfsPhysicalStore: "disk0s2")
        let spoofedSameAsStore = StagingPartitionInfo(deviceIdentifier: "disk0s2", physicalDisk: "disk0", volumeName: "ASIWIN_TMP", sizeBytes: 4 * gib, apfsPhysicalStore: "disk0s2")
        let eraseDisk0s5 = PlannedCommand(stage: .partition, description: "spoof", executable: "/usr/sbin/diskutil", arguments: ["eraseVolume", "free", "none", "disk0s5"], requiresRoot: true, destructive: true)
        let eraseDisk0s2 = PlannedCommand(stage: .partition, description: "spoof2", executable: "/usr/sbin/diskutil", arguments: ["eraseVolume", "free", "none", "disk0s2"], requiresRoot: true, destructive: true)
        #expect(!SafetyPolicy.validateReclaimCommandSafety(eraseDisk0s5, staging: spoofedWin11))
        #expect(!SafetyPolicy.validateReclaimCommandSafety(eraseDisk0s2, staging: spoofedSameAsStore))

        // Controller Dry-Run reclaim executes cleanly with 0 mutations
        let controller = InstallerController(autoStartTelemetryBridge: false)
        controller.detectedStagingPartition = detected
        await controller.reclaimStagingPartition(dryRun: true)
        #expect(!controller.isReclaimingStaging)
        #expect(controller.reclaimStatusMessage?.contains("Dry-Run") == true)
        #expect(FileManager.default.fileExists(atPath: plistURL.path))
    }

    // MARK: - 9. LaunchAgent Plist, Reclaim Script & Staging State Generation

    @Test("LaunchAgent plist, reclaim_staging_partition.sh, and ASIWIN_INSTALL_STATE.json generation are valid")
    func launchAgentPlistAndReclaimScriptGeneration() throws {
        let tmp = FileManager.default.temporaryDirectory.appendingPathComponent("asiwin-agent-test-\(UUID().uuidString)")
        let fakeHome = tmp.appendingPathComponent("Home", isDirectory: true)
        let stageMeta = tmp.appendingPathComponent("StageMeta", isDirectory: true)
        try FileManager.default.createDirectory(at: fakeHome, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmp) }

        let container = makeContainer(totalGiB: 500, freeGiB: 200)
        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: container, requestedWinGiB: nil, autoSelect: true))
        let hw = HardwareSnapshot(
            modelIdentifier: "Mac14,2",
            serialNumber: "AGENTTEST1",
            cpuBrand: "Apple M2",
            architecture: "arm64",
            ramBytes: 16 * gib,
            macOSVersion: "15.2",
            macOSBuild: "24C101",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: container,
            wimlibPath: nil,
            qemuImgPath: nil
        )
        let opts = InstallOptions()

        let artifacts = try StagingReclaimManager.installSupportArtifacts(
            hardware: hw,
            plan: plan,
            options: opts,
            homeDirectory: fakeHome,
            stagingMetaDirectory: stageMeta
        )

        // 1. Validate LaunchAgent XML plist via PropertyListSerialization
        let plistData = try Data(contentsOf: artifacts.launchAgentPlistURL)
        let parsedPlist = try #require(
            PropertyListSerialization.propertyList(from: plistData, options: [], format: nil) as? [String: Any]
        )
        #expect(parsedPlist["Label"] as? String == StagingReclaimManager.launchAgentLabel)
        #expect(parsedPlist["RunAtLoad"] as? Bool == true)
        let progArgs = try #require(parsedPlist["ProgramArguments"] as? [String])
        #expect(progArgs == ["/bin/bash", artifacts.reclaimScriptURL.path, "--auto"])

        // 2. Validate reclaim script content, permissions (0755), and bash syntax (`bash -n`)
        let scriptAttrs = try FileManager.default.attributesOfItem(atPath: artifacts.reclaimScriptURL.path)
        let perms = (scriptAttrs[.posixPermissions] as? NSNumber)?.intValue
        #expect(perms == 0o755)

        let scriptText = try String(contentsOf: artifacts.reclaimScriptURL, encoding: .utf8)
        #expect(scriptText.contains("STAGING_VOL_NAME=\"ASIWIN_TMP\""))
        #expect(scriptText.contains("APFS_STORE=\"disk0s2\""))
        #expect(scriptText.contains("diskutil eraseVolume free none"))
        #expect(scriptText.contains("diskutil apfs resizeContainer \"$APFS_STORE\" 0"))
        #expect(scriptText.contains("ASIWIN_INSTALL_COMPLETE.json"))
        #expect(scriptText.contains("EFI/ASIWIN/install_complete.flag"))
        #expect(scriptText.contains("launchctl bootout"))

        let syntaxCheck = HardwareInspector.runReadOnlyCommand("/bin/bash", arguments: ["-n", artifacts.reclaimScriptURL.path])
        #expect(syntaxCheck.exitCode == 0, "Generated reclaim script failed bash -n: \(syntaxCheck.stderr)")

        // 3. Validate ASIWIN_INSTALL_STATE.json & .asiwin_cleanup_pending & PowerShell first-boot script
        let stateData = try Data(contentsOf: artifacts.stateJSONURL)
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        let decodedState = try decoder.decode(StagingInstallState.self, from: stateData)
        #expect(decodedState.socId == "t8112")
        #expect(decodedState.apfsPhysicalStore == "disk0s2")
        #expect(decodedState.stagingVolumeName == "ASIWIN_TMP")
        #expect(decodedState.stagingSizeBytes == 8 * gib)
        #expect(decodedState.cleanupPending)

        #expect(FileManager.default.fileExists(atPath: artifacts.cleanupPendingURL.path))
        let ps1Text = try String(contentsOf: artifacts.firstBootScriptURL, encoding: .utf8)
        #expect(ps1Text.contains("ASIWIN_INSTALL_COMPLETE.json"))
        #expect(ps1Text.contains("install_complete.flag"))
    }

    // MARK: - 10. Standalone Samsung SSD Bundle & Sibling App Discovery (No /Volumes/w11-dev)

    @Test("Standalone sibling-folder & /Volumes/*/AsiWin-M2-Installer discovery works without /Volumes/w11-dev")
    func standaloneSiblingAndMountedBundleDiscovery() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-standalone-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        let fakeVolumes = tmp.appendingPathComponent("Volumes", isDirectory: true)
        let samsungBundle = fakeVolumes
            .appendingPathComponent("Samsung SSD", isDirectory: true)
            .appendingPathComponent("AsiWin-M2-Installer", isDirectory: true)
        let appBundleURL = samsungBundle.appendingPathComponent("AsiWin Installer.app", isDirectory: true)
        let imagesDir = samsungBundle.appendingPathComponent("images", isDirectory: true)
        let driversDir = samsungBundle.appendingPathComponent("wdk-signed", isDirectory: true)
        let fwDir = samsungBundle.appendingPathComponent("firmware-pack", isDirectory: true)
        let toolsDir = samsungBundle.appendingPathComponent("tools", isDirectory: true)

        for dir in [
            appBundleURL,
            imagesDir,
            driversDir,
            fwDir.appendingPathComponent("brcm", isDirectory: true),
            fwDir.appendingPathComponent("AppleFirmware/isp", isDirectory: true),
            fwDir.appendingPathComponent("j413-vendorfw", isDirectory: true),
            toolsDir
        ] {
            try fm.createDirectory(at: dir, withIntermediateDirectories: true)
        }

        // 1. Create valid ASIBOOT0 t8112 boot.bin
        let bootURL = imagesDir.appendingPathComponent("asiwin-t8112-boot.bin")
        var bootBytes = Data(repeating: 0, count: 4096)
        bootBytes.replaceSubrange(0..<8, with: Data("ASIBOOT0".utf8))
        bootBytes[8] = 0x01
        bootBytes[10] = 0xA0
        bootBytes.replaceSubrange(20..<25, with: Data("t8112".utf8))
        try bootBytes.write(to: bootURL)

        // 2. Create synthetic win11-arm64-l4-installed.qcow2 & winram-l4-signed.img
        let qcowURL = imagesDir.appendingPathComponent("win11-arm64-l4-installed.qcow2")
        var qcowBytes = Data(repeating: 0, count: 4096)
        qcowBytes.replaceSubrange(0..<8, with: Data([0x51, 0x46, 0x49, 0xFB, 0x00, 0x00, 0x00, 0x03]))
        try qcowBytes.write(to: qcowURL)

        let winramURL = imagesDir.appendingPathComponent("winram-l4-signed.img")
        var winramBytes = Data(repeating: 0, count: 4096)
        winramBytes[0x1FE] = 0x55
        winramBytes[0x1FF] = 0xAA
        winramBytes.replaceSubrange(0x200..<0x208, with: Data("EFI PART".utf8))
        try winramBytes.write(to: winramURL)

        // 3. Populate all 8 signed ARM64 WDK drivers (incl. standalone AppleBt) + Vulkan ICD + cert + manifest
        let driverNames = AssetInventory.expectedSignedDriverBundles
        for name in driverNames {
            let sub = driversDir.appendingPathComponent(name, isDirectory: true)
            try fm.createDirectory(at: sub, withIntermediateDirectories: true)
            try Data("sys".utf8).write(to: sub.appendingPathComponent("\(name).sys"))
            try Data("inf".utf8).write(to: sub.appendingPathComponent("\(name).inf"))
            try Data("cat".utf8).write(to: sub.appendingPathComponent("\(name.lowercased()).cat"))
        }
        let vkDir = driversDir.appendingPathComponent("AppleAgxVk", isDirectory: true)
        try fm.createDirectory(at: vkDir, withIntermediateDirectories: true)
        try Data("vk".utf8).write(to: vkDir.appendingPathComponent("AppleAgxVkIcd.dll"))
        try Data("cert".utf8).write(to: driversDir.appendingPathComponent("AsiWinTestCert.cer"))
        try Data("{\"drivers\":8}".utf8).write(to: driversDir.appendingPathComponent("wdk_build_manifest.json"))

        // 4. Populate firmware-pack/ (brcm + AppleFirmware/isp + j413-vendorfw/tpmtfw-j413.bin + manifest)
        try Data("wifi".utf8).write(to: fwDir.appendingPathComponent("brcm/brcmfmac4387c2-pcie.bin"))
        try Data("isp".utf8).write(to: fwDir.appendingPathComponent("AppleFirmware/isp/isp-setfile-j413.bin"))
        try Data("tpmt".utf8).write(to: fwDir.appendingPathComponent("j413-vendorfw/tpmtfw-j413.bin"))
        try Data("{\"ok\":true}".utf8).write(to: fwDir.appendingPathComponent("firmware_manifest.json"))

        // 5. Populate tools/harden_windows_update.ps1
        let bootGuardURL = toolsDir.appendingPathComponent("harden_windows_update.ps1")
        try Data("# boot guard".utf8).write(to: bootGuardURL)

        let m2Hardware = HardwareSnapshot(
            modelIdentifier: "Mac14,2",
            serialNumber: "STANDALONE1",
            cpuBrand: "Apple M2",
            architecture: "arm64",
            ramBytes: 16 * gib,
            macOSVersion: "15.2",
            macOSBuild: "24C101",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: makeContainer(totalGiB: 500, freeGiB: 200),
            wimlibPath: "/opt/homebrew/bin/wimlib-imagex",
            qemuImgPath: "/opt/homebrew/bin/qemu-img"
        )

        // Scenario A: App launched directly from Samsung SSD sibling folder (empty volumesRoot, NO /Volumes/w11-dev)
        let emptyVolumes = tmp.appendingPathComponent("EmptyVolumes", isDirectory: true)
        try fm.createDirectory(at: emptyVolumes, withIntermediateDirectories: true)

        let siblingAssets = ImageInspector.discoverAssets(
            hardware: m2Hardware,
            customRepoRoot: nil,
            bundleURL: appBundleURL,
            volumesRoot: emptyVolumes,
            includeSystemFallbacks: false
        )
        #expect(siblingAssets.standaloneBundleRoot == samsungBundle.standardizedFileURL.path)
        #expect(siblingAssets.bootBinPath == bootURL.standardizedFileURL.path)
        #expect(siblingAssets.bootBinValid)
        #expect(siblingAssets.signedDriversDir == driversDir.standardizedFileURL.path)
        #expect(siblingAssets.signedDriverCount == AssetInventory.expectedSignedDriverCount)
        #expect(siblingAssets.signedInfCount == AssetInventory.expectedSignedDriverCount)
        #expect(siblingAssets.signedDriverNames == AssetInventory.expectedSignedDriverBundles)
        #expect(siblingAssets.appleBtInfPresent)
        #expect(siblingAssets.appleBtBundlePresent)
        #expect(siblingAssets.appleAneBundlePresent)
        #expect(siblingAssets.hasCompleteDriverSet)
        #expect(siblingAssets.missingExpectedDriverBundles.isEmpty)
        #expect(siblingAssets.vulkanIcdPresent)
        #expect(siblingAssets.testCertPath == driversDir.appendingPathComponent("AsiWinTestCert.cer").standardizedFileURL.path)
        #expect(siblingAssets.driverManifestPath == driversDir.appendingPathComponent("wdk_build_manifest.json").standardizedFileURL.path)
        #expect(siblingAssets.firmwarePackDir == fwDir.standardizedFileURL.path)
        #expect(siblingAssets.firmwarePackValid)
        #expect(siblingAssets.bootGuardScriptPath == bootGuardURL.standardizedFileURL.path)

        let siblingImages = ImageInspector.discoverImages(
            repoRoot: nil,
            wimlibPath: nil,
            bundleURL: appBundleURL,
            volumesRoot: emptyVolumes,
            includeSystemFallbacks: false,
            minFileSizeBytes: 1024
        )
        #expect(siblingImages.count == 2)
        #expect(siblingImages[0].fileName == "win11-arm64-l4-installed.qcow2")
        #expect(siblingImages[0].path == qcowURL.standardizedFileURL.path)
        #expect(siblingImages[0].isRecommended)
        #expect(siblingImages[1].fileName == "winram-l4-signed.img")
        #expect(siblingImages[1].isARM64Verified)

        // Verify execution plan built from Samsung SSD paths (containing space "Samsung SSD") passes SafetyPolicy
        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: makeContainer(totalGiB: 500, freeGiB: 200), requestedWinGiB: nil, autoSelect: true))
        let cmds = SafetyPolicy.buildExecutionPlan(
            hardware: m2Hardware,
            image: siblingImages[0],
            plan: plan,
            assets: siblingAssets,
            options: InstallOptions()
        )
        #expect(cmds.contains { $0.arguments.contains(fwDir.standardizedFileURL.path) })
        #expect(cmds.contains { $0.arguments.contains(bootURL.standardizedFileURL.path) })
        for cmd in cmds {
            #expect(SafetyPolicy.validateCommandSafety(cmd), "Standalone command failed SafetyPolicy: \(cmd.renderedCommandLine)")
        }

        // Scenario B: App launched from /Applications/AsiWin Installer.app (no siblings), discovers /Volumes/Samsung SSD/AsiWin-M2-Installer
        let fakeApps = tmp.appendingPathComponent("Applications", isDirectory: true)
        let installedAppURL = fakeApps.appendingPathComponent("AsiWin Installer.app", isDirectory: true)
        try fm.createDirectory(at: installedAppURL, withIntermediateDirectories: true)

        let volumeAssets = ImageInspector.discoverAssets(
            hardware: m2Hardware,
            customRepoRoot: nil,
            bundleURL: installedAppURL,
            volumesRoot: fakeVolumes,
            includeSystemFallbacks: false
        )
        #expect(volumeAssets.standaloneBundleRoot == samsungBundle.standardizedFileURL.path)
        #expect(volumeAssets.bootBinPath == bootURL.standardizedFileURL.path)
        #expect(volumeAssets.bootBinValid)
        #expect(volumeAssets.signedDriverCount == AssetInventory.expectedSignedDriverCount)
        #expect(volumeAssets.appleBtBundlePresent)
        #expect(volumeAssets.appleAneBundlePresent)
        #expect(volumeAssets.hasCompleteDriverSet)
        #expect(volumeAssets.firmwarePackValid)

        let volumeImages = ImageInspector.discoverImages(
            repoRoot: nil,
            wimlibPath: nil,
            bundleURL: installedAppURL,
            volumesRoot: fakeVolumes,
            includeSystemFallbacks: false,
            minFileSizeBytes: 1024
        )
        #expect(volumeImages.first?.path == qcowURL.standardizedFileURL.path)

        // Scenario C: Sibling bundle next to app ALWAYS takes priority over secondary fallback repo
        let fallbackRepo = tmp.appendingPathComponent("FallbackRepo", isDirectory: true)
        try fm.createDirectory(at: fallbackRepo.appendingPathComponent("images", isDirectory: true), withIntermediateDirectories: true)
        try bootBytes.write(to: fallbackRepo.appendingPathComponent("images/asiwin-t8112-boot.bin"))
        try qcowBytes.write(to: fallbackRepo.appendingPathComponent("images/win11-arm64-l4-installed.qcow2"))

        let priorityAssets = ImageInspector.discoverAssets(
            hardware: m2Hardware,
            customRepoRoot: fallbackRepo.path,
            bundleURL: appBundleURL,
            volumesRoot: emptyVolumes,
            includeSystemFallbacks: false
        )
        #expect(priorityAssets.bootBinPath == bootURL.standardizedFileURL.path)

        let priorityImages = ImageInspector.discoverImages(
            repoRoot: fallbackRepo.path,
            wimlibPath: nil,
            bundleURL: appBundleURL,
            volumesRoot: emptyVolumes,
            includeSystemFallbacks: false,
            minFileSizeBytes: 1024
        )
        #expect(priorityImages.first?.path == qcowURL.standardizedFileURL.path)
    }

    // MARK: - 11. Built-In Zero-Homebrew QCOW2 Converter & Live Log Streaming Script

    @Test("Embedded asiwin-qcow2-raw works inside app paths with spaces, passes Preflight without Homebrew, and generates chained partition + live-log script")
    func embeddedQcow2ConverterAndLiveScriptValidation() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-embedded-qcow2-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        // Simulate app running directly from Samsung SSD path containing spaces
        let appURL = tmp
            .appendingPathComponent("Samsung SSD", isDirectory: true)
            .appendingPathComponent("AsiWin-M2-Installer", isDirectory: true)
            .appendingPathComponent("AsiWin Installer.app", isDirectory: true)
        let helperURL = appURL.appendingPathComponent("Contents/Resources/helpers/asiwin-qcow2-raw")
        try fm.createDirectory(at: helperURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data("#!/bin/sh\necho ok\n".utf8).write(to: helperURL)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: helperURL.path)

        let discovered = HardwareInspector.locateQcow2Converter(
            bundleURL: appURL,
            volumesRoot: tmp,
            includeSystemFallbacks: false
        )
        #expect(discovered == helperURL.standardizedFileURL.path)

        let container = makeContainer(totalGiB: 500, freeGiB: 200)
        let hwNoBrew = HardwareSnapshot(
            modelIdentifier: "Mac14,2",
            serialNumber: "NOBREW1",
            cpuBrand: "Apple M2",
            architecture: "arm64",
            ramBytes: 16 * gib,
            macOSVersion: "15.2",
            macOSBuild: "24C101",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: container,
            wimlibPath: nil,
            qemuImgPath: discovered
        )

        // Synthetic QCOW2 with valid 50 GiB virtual size header
        let qcowURL = tmp.appendingPathComponent("win11-arm64-l4-installed.qcow2")
        var qcowHdr = Data(repeating: 0, count: 104)
        qcowHdr.replaceSubrange(0..<8, with: Data([0x51, 0x46, 0x49, 0xFB, 0x00, 0x00, 0x00, 0x03]))
        let virtualBytes: UInt64 = 50 * gib
        for b in 0..<8 {
            qcowHdr[24 + b] = UInt8((virtualBytes >> ((7 - b) * 8)) & 0xFF)
        }
        try qcowHdr.write(to: qcowURL)

        let qcowImg = WindowsImageInfo(
            path: qcowURL.path,
            fileName: "win11-arm64-l4-installed.qcow2",
            kind: .qcow2,
            fileSizeBytes: 9 * gib,
            isARM64Verified: true,
            magicSummary: "QCOW2 v3"
        )
        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: container, requestedWinGiB: 64.0, autoSelect: false))
        let assets = AssetInventory(
            repoRoot: nil,
            bootBinPath: "/tmp/asiwin-t8112-boot.bin",
            bootBinValid: true,
            bootBinSummary: "ASIBOOT0 OK",
            signedDriversDir: "/tmp/wdk-signed",
            signedDriverCount: 8,
            signedDriverNames: AssetInventory.expectedSignedDriverBundles,
            signedInfCount: 8,
            appleBtInfPresent: true,
            appleBtBundlePresent: true,
            vulkanIcdPresent: true,
            firmwarePackDir: "/tmp/firmware-pack",
            firmwarePackValid: true,
            firmwarePackSummary: "FW OK",
            bootGuardScriptPath: "/tmp/harden_windows_update.ps1",
            firmwareCollectorPath: nil
        )
        var liveOpts = InstallOptions()
        liveOpts.mode = .live

        // 1. Preflight MUST pass in LIVE mode with zero Homebrew (no qemu-img blocker)
        let checks = SafetyPolicy.evaluatePreflight(
            hardware: hwNoBrew,
            image: qcowImg,
            plan: plan,
            assets: assets,
            options: liveOpts
        )
        let toolCheck = try #require(checks.first { $0.id == "tools" })
        #expect(toolCheck.severity == .pass)
        #expect(toolCheck.title.contains("Встроенный конвертер"))
        #expect(!toolCheck.detail.contains("brew install qemu"))
        #expect(checks.allSatisfy { $0.severity != .blocker })

        // 2. Plan with 40 GiB WIN11 MUST block for a 50 GiB QCOW2 virtual disk
        let smallPlan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: container, requestedWinGiB: 40.0, autoSelect: false))
        let smallChecks = SafetyPolicy.evaluatePreflight(
            hardware: hwNoBrew,
            image: qcowImg,
            plan: smallPlan,
            assets: assets,
            options: liveOpts
        )
        let spaceCheck = try #require(smallChecks.first { $0.id == "disk_space" })
        #expect(spaceCheck.severity == .blocker)

        // 3. Execution plan MUST chain ASIWIN_TMP -> WINESP (GPT EFI) -> WIN11 -> AsiWin (2.5 GiB APFS Stub),
        //    quote executable with spaces, target /Volumes/WIN11 dynamically, and pass SafetyPolicy
        let cmds = SafetyPolicy.buildExecutionPlan(
            hardware: hwNoBrew,
            image: qcowImg,
            plan: plan,
            assets: assets,
            options: liveOpts
        )
        let partCmds = cmds.filter { $0.stage == .partition }
        #expect(partCmds.count == 6)
        #expect(partCmds[1].arguments == ["addPartition", "disk0s2", "ExFAT", "ASIWIN_TMP", "\(8 * gib)B"])
        #expect(partCmds[2].arguments == ["addPartition", SafetyPolicy.dynamicTmpSliceToken, "%\(PartitionPlan.winEspGptTypeGuid)%", "%noformat%", "\(512 * mib)B"])
        #expect(partCmds[3].arguments == ["addPartition", SafetyPolicy.dynamicWinEspSliceToken, "%\(PartitionPlan.el2VaultGptTypeGuid)%", "%noformat%", "\(64 * mib)B"])
        #expect(partCmds[4].arguments == ["addPartition", SafetyPolicy.dynamicEl2VaultSliceToken, "ExFAT", "WIN11", "\(64 * gib)B"])
        #expect(partCmds[5].arguments == ["addPartition", SafetyPolicy.dynamicWin11SliceToken, "APFS", "AsiWin", "0"])

        let deployCmd = try #require(cmds.first { $0.stage == .deployImage })
        #expect(deployCmd.executable == helperURL.standardizedFileURL.path)
        #expect(deployCmd.arguments.last == "/Volumes/WIN11")
        #expect(deployCmd.renderedCommandLine.hasPrefix("'\(helperURL.standardizedFileURL.path)' "))

        // Stage 4 for QCOW2 must NOT attempt writes to unmounted/read-only /Volumes/WIN11
        let driverCmds = cmds.filter { $0.stage == .injectDrivers }
        #expect(driverCmds.allSatisfy { !$0.arguments.contains(where: { $0.hasPrefix("/Volumes/WIN11") }) })

        for cmd in cmds {
            #expect(SafetyPolicy.validateCommandSafety(cmd), "Command failed SafetyPolicy: \(cmd.renderedCommandLine)")
        }

        // Arbitrary executables with spaces MUST still be rejected!
        let badSpacedExe = PlannedCommand(
            stage: .verify,
            description: "injected space exe",
            executable: "/bin/rm -rf",
            arguments: ["/tmp/x"],
            destructive: true
        )
        #expect(!SafetyPolicy.validateCommandSafety(badSpacedExe))

        // 4. Rendered live script MUST redirect stdin/stdout to live log file and pass `bash -n`
        let script = InstallPipeline.renderPrivilegedScript(
            plannedCommands: cmds,
            options: liveOpts,
            liveLogPath: "/tmp/asiwin-live-test.log"
        )
        #expect(script.contains("exec </dev/null"))
        #expect(script.contains("exec >> '/tmp/asiwin-live-test.log' 2>&1"))
        #expect(script.contains("/bin/launchctl bootout"))

        let scriptFile = tmp.appendingPathComponent("check_live.sh")
        try script.write(to: scriptFile, atomically: true, encoding: .utf8)
        let bashSyntax = HardwareInspector.runReadOnlyCommand("/bin/bash", arguments: ["-n", scriptFile.path])
        #expect(bashSyntax.exitCode == 0, "Live script failed bash -n: \(bashSyntax.stderr)")
    }

    // MARK: - 12. Previous Aborted Install Residue Detection, Auto-Cleanup & Cancel-Rollback Script

    @Test("Leftover WINESP/WIN11/ASIWIN_TMP and unallocated free gap count toward available space, auto-clean in Stage 2, and generate valid cancel-rollback trap")
    func leftoverResidueDetectionAutoCleanupAndCancelRollback() throws {
        // Simulate MacBook Air M2 256 GiB after a previously cancelled install:
        // Macintosh HD APFS was shrunk to 180 GiB (only 28 GiB free -> would wrongly fail < 61.3 GiB!),
        // leaving behind WINESP (300 MiB) + WIN11 (55 GiB) + 10 GiB unallocated free gap = 65+ GiB reclaimable!
        let apfsPlist: [String: Any] = [
            "Containers": [
                [
                    "ContainerReference": "disk3",
                    "CapacityCeiling": NSNumber(value: 180 * gib),
                    "CapacityFree": NSNumber(value: 28 * gib),
                    "DesignatedPhysicalStore": "disk0s2",
                    "Volumes": [
                        ["Name": "Macintosh HD", "Roles": ["System"]],
                        ["Name": "Data", "Roles": ["Data"]]
                    ]
                ]
            ]
        ]
        let diskListPlist: [String: Any] = [
            "AllDisksAndPartitions": [
                [
                    "DeviceIdentifier": "disk0",
                    "Size": NSNumber(value: 251 * gib),
                    "Partitions": [
                        ["DeviceIdentifier": "disk0s1", "VolumeName": "iSCPreboot", "Content": "Apple_APFS_ISC", "Size": NSNumber(value: 524 * mib)],
                        ["DeviceIdentifier": "disk0s2", "VolumeName": "Macintosh HD", "Content": "Apple_APFS", "Size": NSNumber(value: 180 * gib)],
                        ["DeviceIdentifier": "disk0s4", "VolumeName": "WINESP", "Content": "Microsoft Basic Data", "Size": NSNumber(value: 300 * mib)],
                        ["DeviceIdentifier": "disk0s5", "VolumeName": "WIN11", "Content": "Microsoft Basic Data", "Size": NSNumber(value: 55 * gib)],
                        ["DeviceIdentifier": "disk0s3", "VolumeName": "Recovery", "Content": "Apple_APFS_Recovery", "Size": NSNumber(value: 5 * gib)]
                    ]
                ]
            ]
        ]

        let apfsData = try PropertyListSerialization.data(fromPropertyList: apfsPlist, format: .xml, options: 0)
        let listData = try PropertyListSerialization.data(fromPropertyList: diskListPlist, format: .xml, options: 0)

        let containers = HardwareInspector.parseAllEligibleAPFSContainers(apfsPlistData: apfsData, diskListPlistData: listData)
        #expect(containers.count == 1)
        let m2Disk = try #require(containers.first)
        let residue = try #require(m2Disk.residue)
        #expect(residue.hasResidue)
        #expect(residue.slices.count == 2)
        #expect(residue.slices.map(\.deviceIdentifier) == ["disk0s4", "disk0s5"])
        #expect(residue.unallocatedFreeBytes >= 9 * gib)
        #expect(m2Disk.effectiveFreeBytesAfterCleanup >= 90 * gib)

        // MUST NOT falsely report "insufficient space"! Computes clean 55-64 GiB plan from effective space
        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: m2Disk, requestedWinGiB: nil, autoSelect: true))
        #expect(plan.win11Bytes >= 55 * gib)
        #expect(plan.macOSRemainingFreeBytes >= PartitionPlan.minMacOSFreeReserveBytes)

        // Cleanup plan must pass SafetyPolicy AND strictly refuse protected slices (disk0s1..3, Macintosh HD)
        let cleanupCmds = SafetyPolicy.buildLeftoverCleanupPlan(residue: residue)
        #expect(cleanupCmds.contains { $0.arguments == ["eraseVolume", "free", "none", "disk0s4"] })
        #expect(cleanupCmds.contains { $0.arguments == ["eraseVolume", "free", "none", "disk0s5"] })
        #expect(cleanupCmds.contains { $0.arguments == ["apfs", "resizeContainer", "disk0s2", "0"] })
        for cmd in cleanupCmds {
            #expect(SafetyPolicy.validateLeftoverCleanupCommandSafety(cmd, residue: residue))
        }
        let forbiddenEraseS2 = PlannedCommand(stage: .partition, description: "bad s2", executable: "/usr/sbin/diskutil", arguments: ["eraseVolume", "free", "none", "disk0s2"], requiresRoot: true, destructive: true)
        let forbiddenEraseS3 = PlannedCommand(stage: .partition, description: "bad s3", executable: "/usr/sbin/diskutil", arguments: ["eraseVolume", "free", "none", "disk0s3"], requiresRoot: true, destructive: true)
        #expect(!SafetyPolicy.validateCommandSafety(forbiddenEraseS2))
        #expect(!SafetyPolicy.validateCommandSafety(forbiddenEraseS3))
        #expect(!SafetyPolicy.validateLeftoverCleanupCommandSafety(forbiddenEraseS2, residue: residue))

        // Stage 2 of execution plan MUST automatically prepend leftover cleanup + APFS expand("0") BEFORE shrinking!
        let hw = HardwareSnapshot(
            modelIdentifier: "Mac14,2",
            serialNumber: "RESIDUE1",
            cpuBrand: "Apple M2",
            architecture: "arm64",
            ramBytes: 16 * gib,
            macOSVersion: "15.2",
            macOSBuild: "24C101",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: m2Disk,
            wimlibPath: nil,
            qemuImgPath: "/Applications/AsiWin Installer.app/Contents/Resources/helpers/asiwin-qcow2-raw"
        )
        let img = WindowsImageInfo(path: "/tmp/win11-arm64-l4-installed.qcow2", fileName: "win11-arm64-l4-installed.qcow2", kind: .qcow2, fileSizeBytes: 9 * gib, isARM64Verified: true, magicSummary: "QCOW2")
        let cmds = SafetyPolicy.buildExecutionPlan(hardware: hw, image: img, plan: plan, assets: nil, options: InstallOptions(), targetContainer: m2Disk)
        let partCmds = cmds.filter { $0.stage == .partition }
        #expect(partCmds.count == 9) // 2 leftover erases + expand(0) + resize + ASIWIN_TMP + WINESP + ASIWIN_EL2_VAULT + WIN11 + AsiWin Stub
        #expect(partCmds[0].arguments == ["eraseVolume", "free", "none", "disk0s4"])
        #expect(partCmds[1].arguments == ["eraseVolume", "free", "none", "disk0s5"])
        #expect(partCmds[2].arguments == ["apfs", "resizeContainer", "disk0s2", "0"])
        for cmd in cmds {
            #expect(SafetyPolicy.validateCommandSafety(cmd), "Auto-cleanup command failed SafetyPolicy: \(cmd.renderedCommandLine)")
        }

        // Render full auto-rollback live script and verify `bash -n`
        let rollbackScript = InstallPipeline.renderPrivilegedScript(
            plannedCommands: cmds,
            options: InstallOptions(),
            liveLogPath: "/tmp/asiwin-live-rb.log",
            cancelFilePath: "/tmp/asiwin-live-rb.cancel",
            physicalDisk: "disk0",
            apfsPhysicalStore: "disk0s2",
            launchAgentPlistPath: "/tmp/com.asiwin.postinstall-reclaim.plist",
            reclaimScriptPath: "/tmp/reclaim_staging_partition.sh"
        )
        #expect(rollbackScript.contains("asiwin_rollback_on_abort"))
        #expect(rollbackScript.contains("@@ROLLBACK_START@@"))
        #expect(rollbackScript.contains("@@ROLLBACK_DONE@@"))
        #expect(rollbackScript.contains("run_asiwin_cmd 0 /usr/sbin/diskutil"))
        #expect(rollbackScript.contains("run_asiwin_cmd 1 '/Applications/AsiWin Installer.app/Contents/Resources/helpers/asiwin-qcow2-raw'"))

        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-rb-syntax-\(UUID().uuidString)")
        try rollbackScript.write(to: tmp, atomically: true, encoding: .utf8)
        defer { try? fm.removeItem(at: tmp) }
        let syntax = HardwareInspector.runReadOnlyCommand("/bin/bash", arguments: ["-n", tmp.path])
        #expect(syntax.exitCode == 0, "Auto-rollback live script failed bash -n: \(syntax.stderr)")
        #expect(!rollbackScript.contains("/usr/bin/python3"), "Rollback script must NOT invoke /usr/bin/python3 (absent without Xcode CLT)")
        #expect(rollbackScript.contains("asiwin_expand_apfs_if_possible"))
    }

    // MARK: - 13. Non-Adjacent Gap Rejection, APFS MinimumSizeNoGuard Enforcement & Zero-Python Reclaim

    @Test("Non-adjacent 8.6 GiB gap is ignored via APFS limits, APFS snapshot shrink limit blocks upfront, and reclaim script has zero python3")
    func nonAdjacentGapAndAPFSMinShrinkLimitsAndZeroPython() throws {
        // 1. Non-adjacent 8.6 GiB gap behind Recovery: wholeSize - sum(parts) == 8.6 GiB,
        //    BUT `diskutil apfs resizeContainer disk0s2 limits -plist` reports MaximumSize == CurrentSize!
        let apfsPlist: [String: Any] = [
            "Containers": [
                [
                    "ContainerReference": "disk3",
                    "CapacityCeiling": NSNumber(value: 228 * gib),
                    "CapacityFree": NSNumber(value: 95 * gib),
                    "DesignatedPhysicalStore": "disk0s2",
                    "Volumes": [
                        ["Name": "Macintosh HD", "Roles": ["System"]],
                        ["Name": "Data", "Roles": ["Data"]]
                    ]
                ]
            ]
        ]
        let diskListPlist: [String: Any] = [
            "AllDisksAndPartitions": [
                [
                    "DeviceIdentifier": "disk0",
                    "Size": NSNumber(value: 242 * gib), // ~8.6 GiB non-adjacent gap behind Recovery!
                    "Partitions": [
                        ["DeviceIdentifier": "disk0s1", "VolumeName": "iSCPreboot", "Content": "Apple_APFS_ISC", "Size": NSNumber(value: 524 * mib)],
                        ["DeviceIdentifier": "disk0s2", "VolumeName": "Macintosh HD", "Content": "Apple_APFS", "Size": NSNumber(value: 228 * gib)],
                        ["DeviceIdentifier": "disk0s3", "VolumeName": "Recovery", "Content": "Apple_APFS_Recovery", "Size": NSNumber(value: 5 * gib)]
                    ]
                ]
            ]
        ]
        let limitsMaxEqualsCurrent = HardwareInspector.APFSResizeLimits(
            currentSize: 228 * gib,
            minimumSizeNoGuard: 140 * gib,
            minimumSizePreferred: 150 * gib,
            maximumSize: 228 * gib // 0 bytes adjacent!
        )
        let containers = HardwareInspector.parseAllEligibleAPFSContainers(
            apfsPlistData: try PropertyListSerialization.data(fromPropertyList: apfsPlist, format: .xml, options: 0),
            diskListPlistData: try PropertyListSerialization.data(fromPropertyList: diskListPlist, format: .xml, options: 0),
            resizeLimitsByStore: ["disk0s2": limitsMaxEqualsCurrent]
        )
        let m2 = try #require(containers.first)
        #expect(m2.residue == nil, "Non-adjacent 8.6 GiB gap MUST NOT be reported as reclaimable residue")
        #expect(m2.reclaimableResidueBytes == 0)
        #expect(m2.apfsMinShrinkBytes == 140 * gib)

        // Plan must compute strictly against real 228 GiB APFS (never inflated by non-adjacent 8.6 GiB!)
        let goodPlan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: m2, requestedWinGiB: nil, autoSelect: true))
        #expect(goodPlan.currentContainerBytes == 228 * gib)
        #expect(goodPlan.targetMacOSContainerBytes >= 140 * gib + gib)

        // 2. APFS snapshot pinning: 95 GiB logically free, but MinimumSizeNoGuard == 215 GiB (only ~12 GiB shrinkable!)
        let pinnedLimits = HardwareInspector.APFSResizeLimits(
            currentSize: 228 * gib,
            minimumSizeNoGuard: 215 * gib,
            minimumSizePreferred: 220 * gib,
            maximumSize: 228 * gib
        )
        let pinnedContainers = HardwareInspector.parseAllEligibleAPFSContainers(
            apfsPlistData: try PropertyListSerialization.data(fromPropertyList: apfsPlist, format: .xml, options: 0),
            diskListPlistData: try PropertyListSerialization.data(fromPropertyList: diskListPlist, format: .xml, options: 0),
            resizeLimitsByStore: ["disk0s2": pinnedLimits]
        )
        let pinnedM2 = try #require(pinnedContainers.first)
        #expect(SafetyPolicy.maxSafeWindowsGiB(for: pinnedM2) < 32.0)
        #expect(SafetyPolicy.computeAutoPartitionPlan(container: pinnedM2, requestedWinGiB: nil, autoSelect: true) == nil)

        let pinnedChecks = SafetyPolicy.evaluatePreflight(
            hardware: nil,
            image: nil,
            plan: nil,
            assets: nil,
            options: InstallOptions(),
            targetContainer: pinnedM2
        )
        let spaceCheck = try #require(pinnedChecks.first { $0.id == "disk_space" })
        #expect(spaceCheck.severity == .blocker)
        #expect(spaceCheck.title.contains("APFS ограничивает сжатие"))
        #expect(spaceCheck.detail.contains("tmutil thinlocalsnapshots"))

        // 3. Post-install reclaim script must have ZERO python3 dependency and valid bash syntax
        let reclaimScript = StagingReclaimManager.renderReclaimScript(
            apfsPhysicalStore: "disk0s2",
            launchAgentPlistPath: "/tmp/test.plist",
            logPath: "/tmp/test.log"
        )
        #expect(!reclaimScript.contains("/usr/bin/python3"), "reclaim_staging_partition.sh must NOT invoke /usr/bin/python3")
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-reclaim-nopy-\(UUID().uuidString).sh")
        try reclaimScript.write(to: tmp, atomically: true, encoding: .utf8)
        defer { try? fm.removeItem(at: tmp) }
        let bashCheck = HardwareInspector.runReadOnlyCommand("/bin/bash", arguments: ["-n", tmp.path])
        #expect(bashCheck.exitCode == 0, "Zero-python reclaim script failed bash -n: \(bashCheck.stderr)")
    }

    // MARK: - 14. USB-C Companion Setup Validator, Link-Local Filter & Zero-Python Root Worker

    @Test("UsbSetupValidator blocks protected slices/arbitrary ops, enforces link-local USB-C filter, and root worker passes bash -n without python3")
    func usbSetupCompanionValidationAndWorkerSyntax() throws {
        // Link-local USB-C & loopback allowed; Wi-Fi/LAN/public IPs rejected!
        #expect(UsbSetupValidator.isLinkLocalOrLoopbackHost("127.0.0.1"))
        #expect(UsbSetupValidator.isLinkLocalOrLoopbackHost("::1"))
        #expect(UsbSetupValidator.isLinkLocalOrLoopbackHost("169.254.42.17"))
        #expect(UsbSetupValidator.isLinkLocalOrLoopbackHost("fe80::1a2b:3c4d%bridge0"))
        #expect(!UsbSetupValidator.isLinkLocalOrLoopbackHost("192.168.1.50"))
        #expect(!UsbSetupValidator.isLinkLocalOrLoopbackHost("10.0.0.5"))
        #expect(!UsbSetupValidator.isLinkLocalOrLoopbackHost("8.8.8.8"))

        // Reject arbitrary/unknown ops and protected internal slices disk0s1..3
        let badOp = UsbSetupOpRequest(op: "shell", store: nil, slice: nil, physicalDisk: nil, targetBytes: nil, afterTarget: nil, fs: nil, label: nil, sizeArg: nil, srcPath: nil, bundleRoot: nil, bootBinPath: nil, thinBytes: nil, confirm: nil)
        #expect(UsbSetupValidator.validate(badOp) != nil)

        for protectedSlice in ["disk0s1", "disk0s2", "disk0s3"] {
            let badErase = UsbSetupOpRequest(op: "erase_slice", store: nil, slice: protectedSlice, physicalDisk: nil, targetBytes: nil, afterTarget: nil, fs: nil, label: nil, sizeArg: nil, srcPath: nil, bundleRoot: nil, bootBinPath: nil, thinBytes: nil, confirm: nil)
            #expect(UsbSetupValidator.validate(badErase) != nil)
        }

        let goodErase = UsbSetupOpRequest(op: "erase_slice", store: nil, slice: "disk0s5", physicalDisk: nil, targetBytes: nil, afterTarget: nil, fs: nil, label: nil, sizeArg: nil, srcPath: nil, bundleRoot: nil, bootBinPath: nil, thinBytes: nil, confirm: nil)
        #expect(UsbSetupValidator.validate(goodErase) == nil)

        let goodThin = UsbSetupOpRequest(op: "thin_snapshots", store: nil, slice: nil, physicalDisk: nil, targetBytes: nil, afterTarget: nil, fs: nil, label: nil, sizeArg: nil, srcPath: nil, bundleRoot: nil, bootBinPath: nil, thinBytes: 50_000_000_000, confirm: nil)
        #expect(UsbSetupValidator.validate(goodThin) == nil)

        // Root worker script must have ZERO python3, include exec branch, and pass bash -n
        let worker = UsbSetupController.renderRootWorkerScript(
            sessionDir: "/tmp/asiwin-usb-test",
            qcow2HelperPath: "/Applications/AsiWin USB Setup.app/Contents/Resources/helpers/asiwin-qcow2-raw",
            targetUid: getuid()
        )
        #expect(!worker.contains("python3"))
        #expect(worker.contains("asiwin_expand_apfs_if_possible"))
        #expect(worker.contains("asiwin_safe_erase_slice"))
        #expect(worker.contains("exec_cmd.sh"))
        #expect(worker.contains("ASIWIN_QCOW2_HELPER"))
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-usb-worker-\(UUID().uuidString).sh")
        try worker.write(to: tmp, atomically: true, encoding: .utf8)
        defer { try? fm.removeItem(at: tmp) }
        let syn = HardwareInspector.runReadOnlyCommand("/bin/bash", arguments: ["-n", tmp.path])
        #expect(syn.exitCode == 0, "USB worker script failed bash -n: \(syn.stderr)")

        // Private LAN classification for opt-in Wi-Fi fallback
        #expect(UsbSetupValidator.isPrivateLANHost("192.168.1.42"))
        #expect(UsbSetupValidator.isPrivateLANHost("10.0.1.9"))
        #expect(UsbSetupValidator.isPrivateLANHost("172.16.5.4"))
        #expect(!UsbSetupValidator.isPrivateLANHost("172.32.0.1"))
        #expect(!UsbSetupValidator.isPrivateLANHost("8.8.8.8"))
    }

    @Test("UsbSetupController executes arbitrary commands, streams job output, cancels running jobs, and transfers files via /upload and /download")
    @MainActor
    func usbSetupRemoteExecAndFileTransfer() async throws {
        let controller = UsbSetupController(port: 0)
        controller.start()
        defer { controller.shutdown() }

        // Wait for ephemeral port to bind
        for _ in 0..<100 where !controller.serverRunning || controller.boundPort == 0 {
            try await Task.sleep(nanoseconds: 20_000_000)
        }
        #expect(controller.serverRunning)
        #expect(controller.boundPort > 0)

        let base = "http://127.0.0.1:\(controller.boundPort)"
        let session = URLSession(configuration: .ephemeral)
        defer { session.invalidateAndCancel() }
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601

        // 1. GET /health
        let (hData, hResp) = try await session.data(from: URL(string: "\(base)/health")!)
        #expect((hResp as? HTTPURLResponse)?.statusCode == 200)
        let health = try decoder.decode(UsbSetupHealthResponse.self, from: hData)
        #expect(health.execEnabled)
        #expect(!health.requiresCode)
        #expect(health.token == controller.sessionToken)

        // 2. POST /exec (pipe + env + exit code 0)
        var execReq = URLRequest(url: URL(string: "\(base)/exec")!)
        execReq.httpMethod = "POST"
        execReq.setValue("application/json", forHTTPHeaderField: "Content-Type")
        execReq.setValue(health.token, forHTTPHeaderField: "X-AsiWin-Token")
        execReq.httpBody = try JSONEncoder().encode(UsbSetupExecRequest(command: "echo 'hello-m2' | tr 'a-z' 'A-Z' && uname -m", asRoot: false))
        let (eData, eResp) = try await session.data(for: execReq)
        #expect((eResp as? HTTPURLResponse)?.statusCode == 200)
        let started = try decoder.decode(UsbSetupExecStartResponse.self, from: eData)
        let jobId = try #require(started.jobId)

        var snap: UsbSetupJobSnapshot?
        for _ in 0..<100 {
            var jReq = URLRequest(url: URL(string: "\(base)/job?id=\(jobId)&offset=0")!)
            jReq.setValue(health.token, forHTTPHeaderField: "X-AsiWin-Token")
            let (jData, _) = try await session.data(for: jReq)
            let s = try decoder.decode(UsbSetupJobSnapshot.self, from: jData)
            snap = s
            if !s.running { break }
            try await Task.sleep(nanoseconds: 50_000_000)
        }
        let doneSnap = try #require(snap)
        #expect(!doneSnap.running)
        #expect(doneSnap.exitCode == 0)
        #expect(doneSnap.output.contains("HELLO-M2"))

        // 3. POST /exec long sleep + POST /cancel?id=N
        var sleepReq = URLRequest(url: URL(string: "\(base)/exec")!)
        sleepReq.httpMethod = "POST"
        sleepReq.setValue("application/json", forHTTPHeaderField: "Content-Type")
        sleepReq.setValue(health.token, forHTTPHeaderField: "X-AsiWin-Token")
        sleepReq.httpBody = try JSONEncoder().encode(UsbSetupExecRequest(command: "sleep 30", asRoot: false))
        let (sData, _) = try await session.data(for: sleepReq)
        let sleepJobId = try #require(try decoder.decode(UsbSetupExecStartResponse.self, from: sData).jobId)

        try await Task.sleep(nanoseconds: 150_000_000)
        var cancelReq = URLRequest(url: URL(string: "\(base)/cancel?id=\(sleepJobId)")!)
        cancelReq.httpMethod = "POST"
        cancelReq.setValue(health.token, forHTTPHeaderField: "X-AsiWin-Token")
        let (_, cancelResp) = try await session.data(for: cancelReq)
        #expect((cancelResp as? HTTPURLResponse)?.statusCode == 200)

        var cancelledSnap: UsbSetupJobSnapshot?
        for _ in 0..<80 {
            var jReq = URLRequest(url: URL(string: "\(base)/job?id=\(sleepJobId)&offset=0")!)
            jReq.setValue(health.token, forHTTPHeaderField: "X-AsiWin-Token")
            let (jData, _) = try await session.data(for: jReq)
            let s = try decoder.decode(UsbSetupJobSnapshot.self, from: jData)
            cancelledSnap = s
            if !s.running { break }
            try await Task.sleep(nanoseconds: 50_000_000)
        }
        #expect(cancelledSnap?.running == false)
        #expect(cancelledSnap?.cancelled == true)

        // 4. POST /upload?path=... + GET /download?path=... round-trip
        let tmpFile = FileManager.default.temporaryDirectory.appendingPathComponent("asiwin-usb-xfer-\(UUID().uuidString).bin")
        defer { try? FileManager.default.removeItem(at: tmpFile) }
        let payload = Data((0..<4096).map { UInt8($0 & 0xFF) })
        let encPath = tmpFile.path.addingPercentEncoding(withAllowedCharacters: .urlQueryAllowed)!

        var upReq = URLRequest(url: URL(string: "\(base)/upload?path=\(encPath)")!)
        upReq.httpMethod = "POST"
        upReq.setValue(health.token, forHTTPHeaderField: "X-AsiWin-Token")
        upReq.httpBody = payload
        let (upData, upResp) = try await session.data(for: upReq)
        #expect((upResp as? HTTPURLResponse)?.statusCode == 200)
        let upDecoded = try decoder.decode(UsbSetupUploadResponse.self, from: upData)
        #expect(upDecoded.ok)
        #expect(upDecoded.bytes == payload.count)

        var dlReq = URLRequest(url: URL(string: "\(base)/download?path=\(encPath)")!)
        dlReq.setValue(health.token, forHTTPHeaderField: "X-AsiWin-Token")
        let (dlData, dlResp) = try await session.data(for: dlReq)
        #expect((dlResp as? HTTPURLResponse)?.statusCode == 200)
        #expect(dlData == payload)
        #expect((dlResp as? HTTPURLResponse)?.value(forHTTPHeaderField: "X-AsiWin-SHA256") == upDecoded.sha256)
    }

    // MARK: - 15. Mac14,2 (J413 13") & Mac14,15 (J415 15") Hardware Detection & Dynamic 8/16/24 GB RAM Budgets

    @Test("Mac14,2 (J413 13\") and Mac14,15 (J415 15\") board profiles & dynamic 8/16/24 GB guest RAM budgets")
    func m2Air13And15HardwareDetectionAndDynamicRamBudgets() {
        // 13-inch MacBook Air M2 (Mac14,2 / J413): 2560x1664, 4 speakers, tpmtfw-j413.bin, hokkaido
        let soc13 = HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2")
        let board13 = HardwareInspector.resolveBoardProfile(modelIdentifier: "Mac14,2")
        #expect(soc13.socId == "t8112")
        #expect(soc13.supported)
        #expect(soc13.bootBinName == "asiwin-t8112-boot.bin")
        #expect(board13.boardId == "j413")
        #expect(board13.screenWidth == 2560)
        #expect(board13.screenHeight == 1664)
        #expect(board13.speakerCount == 4)
        #expect(board13.tpmtFirmwareName == "tpmtfw-j413.bin")
        #expect(board13.defaultWlanBoardCodename == "hokkaido")

        // 15-inch MacBook Air M2 (Mac14,15 / J415): 2880x1864, 6 speakers, tpmtfw-j415.bin, snake
        let soc15 = HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,15", cpuBrand: "Apple M2")
        let board15 = HardwareInspector.resolveBoardProfile(modelIdentifier: "Mac14,15")
        #expect(soc15.socId == "t8112")
        #expect(soc15.supported)
        #expect(soc15.bootBinName == "asiwin-t8112-boot.bin")
        #expect(board15.boardId == "j415")
        #expect(board15.screenWidth == 2880)
        #expect(board15.screenHeight == 1864)
        #expect(board15.speakerCount == 6)
        #expect(board15.tpmtFirmwareName == "tpmtfw-j415.bin")
        #expect(board15.defaultWlanBoardCodename == "snake")

        // Dynamic guest RAM budgets across 8 / 16 / 24 GB (NEVER hardcoded 8 GiB, strictly 32 MiB aligned!)
        let ram8_13 = HardwareInspector.computeGuestRAMBudget(hostRAMBytes: 8 * gib, boardProfile: board13, isStandalone: true)
        let ram16_13 = HardwareInspector.computeGuestRAMBudget(hostRAMBytes: 16 * gib, boardProfile: board13, isStandalone: true)
        let ram24_13 = HardwareInspector.computeGuestRAMBudget(hostRAMBytes: 24 * gib, boardProfile: board13, isStandalone: true)

        #expect(ram8_13.hostRAMGiB == 8)
        #expect(ram8_13.guestRAMMiB == 7_488)   // 7.3125 GiB (leaves 128 MiB bottom + 576 MiB top)
        #expect(ram8_13.guestRAMBytes % (32 * mib) == 0)
        #expect(ram8_13.guestBaseAddress == 0x8_0800_0000)

        #expect(ram16_13.hostRAMGiB == 16)
        #expect(ram16_13.guestRAMMiB == 15_680) // 15.3125 GiB (exact 0x808000000..0xBDC000000)
        #expect(ram16_13.guestCeilingAddress == 0xB_DC00_0000)
        #expect(ram16_13.guestRAMGiB > 15.0 && ram16_13.guestRAMGiB < 15.5)

        #expect(ram24_13.hostRAMGiB == 24)
        #expect(ram24_13.guestRAMMiB == 23_872) // 23.3125 GiB
        #expect(ram24_13.guestRAMGiB > 23.0)

        // 15" J415 leaves +32 MiB extra top FB/VRAM carveout for 2880x1864 panel
        let ram16_15 = HardwareInspector.computeGuestRAMBudget(hostRAMBytes: 16 * gib, boardProfile: board15, isStandalone: true)
        let ram24_15 = HardwareInspector.computeGuestRAMBudget(hostRAMBytes: 24 * gib, boardProfile: board15, isStandalone: true)
        #expect(ram16_15.guestRAMMiB == 15_648)
        #expect(ram24_15.guestRAMMiB == 23_840)
        #expect(ram16_15.reservedTopMiB == 608)
        #expect(ram16_15.guestRAMBytes % (32 * mib) == 0)

        // Tethered mode uses 0x810000000 base (15,552 MiB = 15.1875 GiB on 16 GiB J413)
        let ram16Tethered = HardwareInspector.computeGuestRAMBudget(hostRAMBytes: 16 * gib, boardProfile: board13, isStandalone: false)
        #expect(ram16Tethered.guestBaseAddress == 0x8_1000_0000)
        #expect(ram16Tethered.guestRAMMiB == 15_552)
    }

    // MARK: - 16. Two-Stage Native GPT Layout, Zero FAT32 WIM Copy & AsiWin APFS Stub OS (kmutil -v /Volumes/AsiWin)

    @Test("Two-stage GPT planner places ASIWIN_TMP after Macintosh HD, creates AsiWin 2.5 GiB APFS Stub, eliminates FAT32 WIM copy, and targets /Volumes/AsiWin for kmutil")
    func twoStageNativeGptLayoutAndAsiWinStubOS() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-stubos-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        let container = makeContainer(totalGiB: 512, freeGiB: 250)
        let hw15 = HardwareSnapshot(
            modelIdentifier: "Mac14,15",
            serialNumber: "J415TEST1",
            cpuBrand: "Apple M2",
            architecture: "arm64",
            ramBytes: 24 * gib,
            macOSVersion: "15.3",
            macOSBuild: "24D60",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,15", cpuBrand: "Apple M2"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: container,
            wimlibPath: nil, // MUST pass Preflight WITHOUT Homebrew wimlib!
            qemuImgPath: nil
        )

        // Large 7 GiB Windows 11 ARM64 ISO (> 4 GiB FAT32 limit!)
        let isoImg = WindowsImageInfo(
            path: "/Users/test/Downloads/Win11_25H2_English_ARM64.iso",
            fileName: "Win11_25H2_English_ARM64.iso",
            kind: .iso,
            fileSizeBytes: 7 * gib,
            isARM64Verified: true,
            magicSummary: "UDF ISO (NSR02 @ 0x8801) OK"
        )
        // Also test .esd detection
        let esdURL = tmp.appendingPathComponent("install_arm64.esd")
        var esdBytes = Data(repeating: 0, count: 256)
        esdBytes.replaceSubrange(0..<8, with: Data([0x4D, 0x53, 0x57, 0x49, 0x4D, 0x00, 0x00, 0x00]))
        try esdBytes.write(to: esdURL)
        let esdInfo = ImageInspector.inspectImage(at: esdURL)
        #expect(esdInfo.kind == .esd)
        #expect(esdInfo.isARM64Verified)

        let stagingBytes = SafetyPolicy.computeStagingPartitionBytes(for: isoImg)
        #expect(stagingBytes == 10 * gib)
        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(
            container: container,
            requestedWinGiB: 100.0,
            autoSelect: false,
            stagingBytes: stagingBytes
        ))
        #expect(plan.stagingBytes == 10 * gib)
        #expect(plan.winEspBytes == 512 * mib)
        #expect(plan.el2VaultBytes == 64 * mib)
        #expect(plan.win11Bytes == 100 * gib)
        #expect(plan.stubOsBytes == 2_560 * mib)
        #expect(plan.macOSRemainingFreeBytes >= PartitionPlan.minMacOSFreeReserveBytes)

        var opts = InstallOptions()
        opts.mode = .live
        let assets = AssetInventory(
            repoRoot: tmp.path,
            bootBinPath: "/tmp/asiwin-t8112-boot.bin",
            bootBinValid: true,
            bootBinSummary: "ASIBOOT0 OK",
            signedDriversDir: "/tmp/wdk-signed",
            signedDriverCount: 8,
            signedDriverNames: AssetInventory.expectedSignedDriverBundles,
            signedInfCount: 8,
            appleBtInfPresent: true,
            appleBtBundlePresent: true,
            vulkanIcdPresent: true,
            bootGuardScriptPath: "/tmp/harden_windows_update.ps1",
            firmwareCollectorPath: nil
        )

        // Preflight MUST pass in LIVE mode for ISO even with wimlibPath == nil (zero Homebrew!)
        let checks = SafetyPolicy.evaluatePreflight(hardware: hw15, image: isoImg, plan: plan, assets: assets, options: opts)
        #expect(checks.allSatisfy { $0.severity != .blocker })

        let cmds = SafetyPolicy.buildExecutionPlan(hardware: hw15, image: isoImg, plan: plan, assets: assets, options: opts)
        let partCmds = cmds.filter { $0.stage == .partition }
        #expect(partCmds.count == 6)
        // Exact order: 0=shrink Macintosh HD, 1=ASIWIN_TMP, 2=WINESP (512 MiB EFI), 3=ASIWIN_EL2_VAULT (64 MiB raw), 4=WIN11, 5=AsiWin (APFS 2.5 GiB Stub)
        #expect(partCmds[0].arguments.prefix(3) == ["apfs", "resizeContainer", "disk0s2"])
        #expect(partCmds[1].arguments == ["addPartition", "disk0s2", "ExFAT", "ASIWIN_TMP", "\(10 * gib)B"])
        #expect(partCmds[2].arguments == ["addPartition", SafetyPolicy.dynamicTmpSliceToken, "%C12A7328-F81F-11D2-BA4B-00A0C93EC93B%", "%noformat%", "\(512 * mib)B"])
        #expect(partCmds[3].arguments == ["addPartition", SafetyPolicy.dynamicWinEspSliceToken, "%\(PartitionPlan.el2VaultGptTypeGuid)%", "%noformat%", "\(64 * mib)B"])
        #expect(partCmds[4].arguments == ["addPartition", SafetyPolicy.dynamicEl2VaultSliceToken, "ExFAT", "WIN11", "\(100 * gib)B"])
        #expect(partCmds[5].arguments == ["addPartition", SafetyPolicy.dynamicWin11SliceToken, "APFS", "AsiWin", "0"])

        // ZERO FAT32 WIM apply or writes to /Volumes/WIN11 from macOS!
        #expect(!cmds.contains { $0.executable.contains("wimlib") })
        #expect(!cmds.contains { $0.stage == .deployImage && $0.arguments.contains("/Volumes/WIN11") })
        #expect(cmds.contains { $0.stage == .deployImage && $0.arguments.contains("/Volumes/ASIWIN_TMP/AsiWinStaging/sources") })
        #expect(cmds.contains { $0.stage == .injectDrivers && $0.arguments.contains("/Volumes/ASIWIN_TMP/ASIWIN_DEPLOY.json") })
        #expect(cmds.contains { $0.stage == .stageBootStub && $0.arguments.contains("/Volumes/AsiWin/setup_1tr.sh") })
        #expect(cmds.contains { $0.stage == .stageBootStub && $0.arguments.contains("/Volumes/AsiWin/asiwin-t8112-boot.bin") })
        #expect(cmds.contains { $0.stage == .stageBootStub && $0.arguments.contains("/Volumes/WINESP/m1n1/boot.bin") })

        for cmd in cmds {
            #expect(SafetyPolicy.validateCommandSafety(cmd), "Command failed SafetyPolicy: \(cmd.renderedCommandLine)")
        }

        // kmutil MUST target /Volumes/AsiWin and NEVER /Volumes/WIN11 or /Volumes/Macintosh HD!
        let recCmd = SafetyPolicy.buildRecoveryBootCommand(hardware: hw15, assets: assets, options: opts)
        #expect(recCmd.contains("/Volumes/AsiWin/setup_1tr.sh"))
        #expect(recCmd.contains("-v /Volumes/AsiWin"))
        #expect(!recCmd.contains("-v /Volumes/WIN11"))

        let badKmutilWin11 = PlannedCommand(
            stage: .stageBootStub,
            description: "forbidden kmutil WIN11",
            executable: "/usr/bin/kmutil",
            arguments: ["configure-boot", "-c", "/Volumes/AsiWin/asiwin-t8112-boot.bin", "--raw", "--entry-point", "2048", "--lowest-virtual-address", "0", "-v", "/Volumes/WIN11"],
            requiresRoot: true,
            destructive: true
        )
        let badKmutilMacOS = PlannedCommand(
            stage: .stageBootStub,
            description: "forbidden kmutil Macintosh HD",
            executable: "/usr/bin/kmutil",
            arguments: ["configure-boot", "-c", "/Volumes/AsiWin/asiwin-t8112-boot.bin", "-v", "/Volumes/Macintosh HD"],
            requiresRoot: true,
            destructive: true
        )
        let goodKmutilStub = PlannedCommand(
            stage: .stageBootStub,
            description: "valid kmutil AsiWin Stub",
            executable: "/usr/bin/kmutil",
            arguments: ["configure-boot", "-c", "/Volumes/AsiWin/asiwin-t8112-boot.bin", "--raw", "--entry-point", "2048", "--lowest-virtual-address", "0", "-v", "/Volumes/AsiWin"],
            requiresRoot: true,
            destructive: true
        )
        #expect(!SafetyPolicy.validateCommandSafety(badKmutilWin11))
        #expect(!SafetyPolicy.validateCommandSafety(badKmutilMacOS))
        #expect(SafetyPolicy.validateCommandSafety(goodKmutilStub))

        // Materialize AsiWin APFS Stub OS files and validate SystemVersion.plist, PlatformSupport.plist & setup_1tr.sh (`bash -n`)
        let stubRoot = tmp.appendingPathComponent("AsiWinStub", isDirectory: true)
        let stubArtifacts = try StubOSManager.materializeStubOSFiles(
            at: stubRoot,
            bootBinName: "asiwin-t8112-boot.bin",
            macOSVersion: "15.3",
            macOSBuild: "24D60",
            supportedModels: ["Mac14,2", "Mac14,15"],
            winFlagsHex: "0x001F07FF"
        )
        let sysVerPlist = try #require(
            PropertyListSerialization.propertyList(from: try Data(contentsOf: stubArtifacts.systemVersionPlistURL), options: [], format: nil) as? [String: Any]
        )
        #expect(sysVerPlist["ProductVersion"] as? String == "15.3")
        #expect(sysVerPlist["ProductBuildVersion"] as? String == "24D60")

        let platSupPlist = try #require(
            PropertyListSerialization.propertyList(from: try Data(contentsOf: stubArtifacts.platformSupportPlistURL), options: [], format: nil) as? [String: Any]
        )
        let models = try #require(platSupPlist["SupportedModelProperties"] as? [String])
        #expect(models.contains("Mac14,2"))
        #expect(models.contains("Mac14,15"))

        let setup1TRText = try String(contentsOf: stubArtifacts.setup1TRScriptURL, encoding: .utf8)
        #expect(setup1TRText.contains("kmutil configure-boot -c \"${BOOT_BIN}\" --raw --entry-point 2048 --lowest-virtual-address 0 -v \"${STUB_VOL}\""))
        #expect(setup1TRText.contains("STUB_VOL=\"/Volumes/AsiWin\""))
        #expect(!setup1TRText.contains("python3"))
        let bashCheck = HardwareInspector.runReadOnlyCommand("/bin/bash", arguments: ["-n", stubArtifacts.setup1TRScriptURL.path])
        #expect(bashCheck.exitCode == 0, "setup_1tr.sh failed bash -n: \(bashCheck.stderr)")
    }

    // MARK: - 17. Dynamic Local vendorfw Extractor (J413 hokkaido & J415 snake, No Hardcoded maldives)

    @Test("Dynamic vendorfw parses IODeviceTree for J413 (hokkaido) and J415 (snake), extracts local blobs + tpmtfw, and packs with --mtp-fw & --win-flags 0x001F07FF")
    func dynamicVendorFirmwareExtractorJ413AndJ415() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-vendorfw-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        // 1. Mock IODeviceTree output for 13" MacBook Air M2 (Mac14,2 / J413 / hokkaido / X0)
        //    Hex 5830 = ASCII "X0"
        let mockIoregJ413 = """
        +-o Root <class IORegistryEntry>
          "model" = <"Mac14,2">
          "compatible" = <"J413AP","Mac14,2","AppleARM">
          +-o wlan@0
            "compatible" = <"wlan-pcie,bcm4387","apple,hokkaido">
            "module-instance" = <"hokkaido">
            "brcm,board-type" = <"apple,hokkaido">
            "wifi-antenna-sku-info" = <01000000000000005830000000000000>
        """
        let id13 = VendorFirmwareExtractor.parseIODeviceTree(ioregOutput: mockIoregJ413)
        #expect(id13.hwModel == "Mac14,2")
        #expect(id13.boardId == "j413")
        #expect(id13.wlanBoardCodename == "hokkaido")
        #expect(id13.wlanBoardCodename != "maldives")
        #expect(id13.antennaSku == "X0")
        #expect(id13.canonicalWifiPrefix == "brcmfmac4387c2-pcie.apple,hokkaido-X0")
        #expect(id13.canonicalBtPrefix == "brcmbt4387c2-apple,hokkaido-X0")
        #expect(id13.tpmtFirmwareFileName == "tpmtfw-j413.bin")

        // 2. Mock IODeviceTree output for 15" MacBook Air M2 (Mac14,15 / J415 / snake / X3)
        //    Hex 5833 = ASCII "X3"
        let mockIoregJ415 = """
        +-o Root <class IORegistryEntry>
          "model" = <"Mac14,15">
          "compatible" = <"J415AP","Mac14,15","AppleARM">
          +-o wlan@0
            "compatible" = <"wlan-pcie,bcm4387","apple,snake">
            "module-instance" = <"snake">
            "wifi-antenna-sku-info" = <01000000000000005833000000000000>
        """
        let id15 = VendorFirmwareExtractor.parseIODeviceTree(ioregOutput: mockIoregJ415)
        #expect(id15.hwModel == "Mac14,15")
        #expect(id15.boardId == "j415")
        #expect(id15.wlanBoardCodename == "snake")
        #expect(id15.wlanBoardCodename != "maldives")
        #expect(id15.antennaSku == "X3")
        #expect(id15.canonicalWifiPrefix == "brcmfmac4387c2-pcie.apple,snake-X3")
        #expect(id15.canonicalBtPrefix == "brcmbt4387c2-apple,snake-X3")
        #expect(id15.tpmtFirmwareFileName == "tpmtfw-j415.bin")

        // 3. Build mock read-only macOS firmware roots containing maldives (distractor!) + hokkaido-X0 + snake-X3 + Preboot tpmtfw + ISP
        let wifiDir = tmp.appendingPathComponent("usr/share/firmware/wifi/C-4387__s-C2", isDirectory: true)
        let btDir = tmp.appendingPathComponent("usr/share/firmware/bluetooth", isDirectory: true)
        let prebootFwDir = tmp.appendingPathComponent("System/Volumes/Preboot/ABCD-1234/usr/standalone/firmware", isDirectory: true)
        let prebootIspDir = tmp.appendingPathComponent("System/Volumes/Preboot/ABCD-1234/restore/Firmware/isp_bni", isDirectory: true)
        for d in [wifiDir, btDir, prebootFwDir, prebootIspDir] {
            try fm.createDirectory(at: d, withIntermediateDirectories: true)
        }

        // Distractor maldives blobs MUST NOT be selected for J413 or J415!
        try Data("WRONG_MALDIVES".utf8).write(to: wifiDir.appendingPathComponent("maldives-X0.trx"))
        try Data("WRONG_MALDIVES_TXT".utf8).write(to: wifiDir.appendingPathComponent("P-maldives-X0_M-TPHN.txt"))

        // Real J413 hokkaido-X0 blobs
        try Data("HOKKAIDO_TRX_FW".utf8).write(to: wifiDir.appendingPathComponent("hokkaido-X0.trx"))
        try Data("HOKKAIDO_NVRAM".utf8).write(to: wifiDir.appendingPathComponent("P-hokkaido-X0_M-TPHN_V-u__m-5.1.txt"))
        try Data("HOKKAIDO_CLMB".utf8).write(to: wifiDir.appendingPathComponent("hokkaido-X0.clmb"))
        try Data("HOKKAIDO_TXCB".utf8).write(to: wifiDir.appendingPathComponent("hokkaido-X0.txcb"))
        try Data("HOKKAIDO_BT_PTB".utf8).write(to: btDir.appendingPathComponent("BCM4387C2_Final_PCIE_macOS_HokkaidoES2.ptb"))
        try Data("HOKKAIDO_BT_BIN".utf8).write(to: btDir.appendingPathComponent("BCM4387C2_24.2_PCIE_macOS_HokkaidoES2.bin"))
        try Data("TPMT_J413_BLOB".utf8).write(to: prebootFwDir.appendingPathComponent("tpmtfw-j413.bin"))
        try Data("ISP_FW_T8112".utf8).write(to: prebootIspDir.appendingPathComponent("adc-t8112-isp.im4p"))
        try Data("ISP_SETFILE_J413".utf8).write(to: prebootIspDir.appendingPathComponent("isp-setfile-j413.bin"))

        // Real J415 snake-X3 blobs
        try Data("SNAKE_TRX_FW".utf8).write(to: wifiDir.appendingPathComponent("snake-X3.trx"))
        try Data("SNAKE_NVRAM".utf8).write(to: wifiDir.appendingPathComponent("P-snake-X3_M-TPHN.txt"))
        try Data("SNAKE_CLMB".utf8).write(to: wifiDir.appendingPathComponent("snake-X3.clmb"))
        try Data("SNAKE_TXCB".utf8).write(to: wifiDir.appendingPathComponent("snake-X3.txcb"))
        try Data("SNAKE_BT_PTB".utf8).write(to: btDir.appendingPathComponent("BCM4387C2_Final_PCIE_macOS_SnakeES2.ptb"))
        try Data("TPMT_J415_BLOB".utf8).write(to: prebootFwDir.appendingPathComponent("tpmtfw-j415.bin"))
        try Data("ISP_SETFILE_J415".utf8).write(to: prebootIspDir.appendingPathComponent("isp-setfile-j415.bin"))

        let searchRoots = [
            tmp.appendingPathComponent("usr/share/firmware/wifi", isDirectory: true),
            btDir,
            tmp.appendingPathComponent("System/Volumes/Preboot", isDirectory: true)
        ]

        let out13 = tmp.appendingPathComponent("stage-j413", isDirectory: true)
        let manifest13 = try VendorFirmwareExtractor.extractLocalVendorFirmware(identity: id13, to: out13, searchRoots: searchRoots, dryRun: false)
        #expect(manifest13.extractedLocally)
        #expect(!manifest13.redistributedAppleBlobs)
        #expect(manifest13.extractedTpmtFirmwareRelativePath == "j413-vendorfw/tpmtfw-j413.bin")
        #expect(try String(contentsOf: out13.appendingPathComponent("brcm/brcmfmac4387c2-pcie.apple,hokkaido-X0.bin"), encoding: .utf8) == "HOKKAIDO_TRX_FW")
        #expect(try String(contentsOf: out13.appendingPathComponent("brcm/brcmfmac4387c2-pcie.apple,hokkaido-X0.txt"), encoding: .utf8) == "HOKKAIDO_NVRAM")
        #expect(try String(contentsOf: out13.appendingPathComponent("brcm/brcmfmac4387c2-pcie.apple,hokkaido-X0.clmb"), encoding: .utf8) == "HOKKAIDO_CLMB")
        #expect(try String(contentsOf: out13.appendingPathComponent("brcm/brcmfmac4387c2-pcie.apple,hokkaido-X0.txcap_blob"), encoding: .utf8) == "HOKKAIDO_TXCB")
        #expect(try String(contentsOf: out13.appendingPathComponent("brcm/brcmbt4387c2-apple,hokkaido-X0.ptb"), encoding: .utf8) == "HOKKAIDO_BT_PTB")
        #expect(try String(contentsOf: out13.appendingPathComponent("j413-vendorfw/tpmtfw-j413.bin"), encoding: .utf8) == "TPMT_J413_BLOB")
        #expect(fm.fileExists(atPath: out13.appendingPathComponent("AppleFirmware/isp/isp-fw.bin").path))
        #expect(fm.fileExists(atPath: out13.appendingPathComponent("AppleFirmware/isp/isp-setfile-j413.bin").path))
        #expect(fm.fileExists(atPath: out13.appendingPathComponent("vendorfw_manifest.json").path))

        let out15 = tmp.appendingPathComponent("stage-j415", isDirectory: true)
        let manifest15 = try VendorFirmwareExtractor.extractLocalVendorFirmware(identity: id15, to: out15, searchRoots: searchRoots, dryRun: false)
        #expect(manifest15.extractedTpmtFirmwareRelativePath == "j415-vendorfw/tpmtfw-j415.bin")
        #expect(try String(contentsOf: out15.appendingPathComponent("brcm/brcmfmac4387c2-pcie.apple,snake-X3.bin"), encoding: .utf8) == "SNAKE_TRX_FW")
        #expect(try String(contentsOf: out15.appendingPathComponent("brcm/brcmbt4387c2-apple,snake-X3.ptb"), encoding: .utf8) == "SNAKE_BT_PTB")
        #expect(try String(contentsOf: out15.appendingPathComponent("j415-vendorfw/tpmtfw-j415.bin"), encoding: .utf8) == "TPMT_J415_BLOB")

        // Verify pack command passes --mtp-fw <extracted tpmtfw> and --win-flags 0x001F07FF and passes SafetyPolicy
        let packCmd = VendorFirmwareExtractor.buildBootPackCommand(
            packerScriptPath: "/Users/test/w11/hypervisor/pack_boot_bin.py",
            m1n1Path: "/tmp/m1n1.bin",
            uefiFdPath: "/tmp/ASIWIN_EFI.fd",
            socId: "t8112",
            mtpFirmwarePath: out15.appendingPathComponent("j415-vendorfw/tpmtfw-j415.bin").path,
            outputBootBinPath: "/Volumes/AsiWin/asiwin-t8112-boot.bin",
            winFlagsHex: "0x001F07FF"
        )
        #expect(packCmd.arguments.contains("--mtp-fw"))
        #expect(packCmd.arguments.contains(out15.appendingPathComponent("j415-vendorfw/tpmtfw-j415.bin").path))
        #expect(packCmd.arguments.contains("--win-flags"))
        #expect(packCmd.arguments.contains("0x001F07FF"))
        #expect(SafetyPolicy.validateCommandSafety(packCmd))

        // Verify unsafe output paths are strictly refused
        #expect(throws: VendorFirmwareError.self) {
            try VendorFirmwareExtractor.validateSafeOutputDirectory(URL(fileURLWithPath: "/System/Library/VendorFW"))
        }
        #expect(throws: VendorFirmwareError.self) {
            try VendorFirmwareExtractor.validateSafeOutputDirectory(URL(fileURLWithPath: "/Preboot/fw"))
        }
    }

    // MARK: - 18. Dynamic Specialize.xml (SpBcd) XML Node Stripper (UTF-8 & UTF-16, Any Win11 Build)

    @Test("Dynamic Specialize.xml patcher removes ONLY spbcd.dll nodes while preserving all other imaging/component nodes and UTF-8/UTF-16 encoding")
    func dynamicSpecializeXmlSpBcdPatcher() throws {
        let sampleXml = """
        <?xml version="1.0" encoding="utf-8"?>
        <sysprepOrder>
          <imaging exclude="">
            <assemblyIdentity name="Microsoft-Windows-BootEnvironment-Core-BootManager" processorArchitecture="arm64" version="10.0.26200.1"/>
            <sysprepOrder order="0x0600">
              <sysprepModule methodName="Sysprep_Specialize_Bcd" moduleName="$(runtime.system32)\\spbcd.dll"/>
            </sysprepOrder>
          </imaging>
          <imaging exclude="">
            <assemblyIdentity name="Microsoft-Windows-Shell-Setup" processorArchitecture="arm64" version="10.0.26200.1"/>
            <sysprepOrder order="0x1D00">
              <sysprepModule methodName="Sysprep_Specialize_Shell" moduleName="$(runtime.system32)\\shsetup.dll"/>
            </sysprepOrder>
          </imaging>
          <imaging exclude="">
            <assemblyIdentity name="Microsoft-Windows-Mixed-Provider" processorArchitecture="arm64" version="10.0.26200.1"/>
            <sysprepOrder order="0x1E00">
              <sysprepModule methodName="Sysprep_Specialize_BcdLegacy" moduleName="$(runtime.system32)\\SpBcd.DLL"/>
              <sysprepModule methodName="Sysprep_Specialize_Net" moduleName="$(runtime.system32)\\spnet.dll"/>
            </sysprepOrder>
          </imaging>
          <component name="Microsoft-Windows-BootCfg-SpBcd">
            <sysprepModule methodName="SpBcdRun" moduleName="$(runtime.system32)\\spbcd.dll"/>
          </component>
          <component name="Microsoft-Windows-Security-SPP">
            <sysprepModule methodName="SppSpecialize" moduleName="$(runtime.system32)\\sppsvc.dll"/>
          </component>
        </sysprepOrder>
        """

        // 1. UTF-8 test
        let utf8Res = try SpecializeXmlPatcher.patch(data: Data(sampleXml.utf8))
        #expect(utf8Res.wasModified)
        #expect(utf8Res.encoding == .utf8)
        #expect(utf8Res.removedNodeCount == 3) // dedicated <imaging>, mixed <sysprepModule>, dedicated <component>
        #expect(utf8Res.preservedNodeCount == 3) // Shell-Setup <imaging>, Mixed-Provider <imaging>, Security-SPP <component>
        #expect(!utf8Res.patchedXMLString.lowercased().contains("spbcd.dll"))
        #expect(utf8Res.patchedXMLString.contains("shsetup.dll"))
        #expect(utf8Res.patchedXMLString.contains("spnet.dll"))
        #expect(utf8Res.patchedXMLString.contains("sppsvc.dll"))
        // Strictly valid XML re-parse
        let reparsedUtf8 = try XMLDocument(data: utf8Res.patchedData, options: [])
        #expect(reparsedUtf8.rootElement()?.name == "sysprepOrder")

        // Idempotency check: re-patching produces 0 removals
        let idempotent = try SpecializeXmlPatcher.patch(data: utf8Res.patchedData)
        #expect(!idempotent.wasModified)
        #expect(idempotent.removedNodeCount == 0)

        // 2. UTF-16LE with BOM test (common on Windows 11 Sysprep XML files)
        let utf16Xml = sampleXml.replacingOccurrences(of: "encoding=\"utf-8\"", with: "encoding=\"utf-16\"")
        var utf16LeData = Data([0xFF, 0xFE])
        utf16LeData.append(try #require(utf16Xml.data(using: .utf16LittleEndian)))

        let utf16Res = try SpecializeXmlPatcher.patch(data: utf16LeData)
        #expect(utf16Res.wasModified)
        #expect(utf16Res.encoding == .utf16LEWithBOM)
        #expect(utf16Res.removedNodeCount == 3)
        #expect(utf16Res.patchedData.prefix(2) == Data([0xFF, 0xFE]))
        #expect(!utf16Res.patchedXMLString.lowercased().contains("spbcd.dll"))
        #expect(utf16Res.patchedXMLString.contains("shsetup.dll"))
        #expect(utf16Res.patchedXMLString.contains("spnet.dll"))
        let reparsedUtf16 = try XMLDocument(data: utf16Res.patchedData, options: [])
        #expect(reparsedUtf16.rootElement()?.name == "sysprepOrder")

        // 2b. UTF-8 with BOM & UTF-16BE with BOM tests
        var utf8BomData = Data([0xEF, 0xBB, 0xBF])
        utf8BomData.append(Data(sampleXml.utf8))
        let utf8BomRes = try SpecializeXmlPatcher.patch(data: utf8BomData)
        #expect(utf8BomRes.encoding == .utf8WithBOM)
        #expect(utf8BomRes.patchedData.prefix(3) == Data([0xEF, 0xBB, 0xBF]))
        #expect(!utf8BomRes.patchedXMLString.lowercased().contains("spbcd.dll"))

        var utf16BeData = Data([0xFE, 0xFF])
        utf16BeData.append(try #require(utf16Xml.data(using: .utf16BigEndian)))
        let utf16BeRes = try SpecializeXmlPatcher.patch(data: utf16BeData)
        #expect(utf16BeRes.encoding == .utf16BEWithBOM)
        #expect(utf16BeRes.patchedData.prefix(2) == Data([0xFE, 0xFF]))
        #expect(!utf16BeRes.patchedXMLString.lowercased().contains("spbcd.dll"))

        // 3. File patching with automatic `.asiwin-orig` backup
        let tmp = FileManager.default.temporaryDirectory.appendingPathComponent("asiwin-spbcd-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmp) }
        let fileURL = tmp.appendingPathComponent("Specialize.xml")
        try utf16LeData.write(to: fileURL)
        let fileRes = try SpecializeXmlPatcher.patchFile(at: fileURL, backupOriginal: true)
        #expect(fileRes.wasModified)
        #expect(FileManager.default.fileExists(atPath: fileURL.appendingPathExtension("asiwin-orig").path))
        let diskPatched = try SpecializeXmlPatcher.detectEncodingAndDecode(try Data(contentsOf: fileURL))
        #expect(diskPatched.encoding == .utf16LEWithBOM)
        #expect(!diskPatched.text.lowercased().contains("spbcd.dll"))
    }

    // MARK: - 19. ASIWIN_DEPLOY.json Round-Trip, Phase-2 WinPE Script & StagingReclaimManager GPT GUID Safety

    @Test("ASIWIN_DEPLOY.json round-trips all fields, Phase-2 WinPE script validates GUID/4Kn/DISM/SpBcd/4-entry BCD/chkdsk, and StagingReclaimManager enforces exact GPT GUID safety")
    func deployJsonRoundTripPhase2ScriptAndReclaimGuidSafety() throws {
        let win11Guid = "11111111-2222-3333-4444-555555555511"
        let winEspGuid = "EEEEEEEE-2222-3333-4444-5555555555E5"
        let tmpGuid = "AAAAAAAA-2222-3333-4444-5555555555AA"
        let stubGuid = "A51A5100-2222-3333-4444-5555555555A5"

        var opts = InstallOptions()
        opts.selectedWimIndex = 6
        opts.adminUser = "NikitaAdmin"
        opts.timezone = "Europe/Moscow"

        let hw15 = HardwareSnapshot(
            modelIdentifier: "Mac14,15",
            serialNumber: "J415DEPLOY",
            cpuBrand: "Apple M2",
            architecture: "arm64",
            ramBytes: 24 * gib,
            macOSVersion: "15.3",
            macOSBuild: "24D60",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,15", cpuBrand: "Apple M2"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: makeContainer(totalGiB: 1000, freeGiB: 500),
            wimlibPath: nil,
            qemuImgPath: nil
        )
        let isoImg = WindowsImageInfo(
            path: "/tmp/Win11_25H2_ARM64.iso",
            fileName: "Win11_25H2_ARM64.iso",
            kind: .iso,
            fileSizeBytes: 6_500 * mib,
            isARM64Verified: true,
            magicSummary: "UDF ISO"
        )
        let id15 = IODeviceTreeIdentity(
            hwModel: "Mac14,15",
            boardId: "j415",
            wlanBoardCodename: "snake",
            antennaSku: "X3"
        )

        let manifest = Phase2DeployGenerator.makeDeployManifest(
            hardware: hw15,
            image: isoImg,
            options: opts,
            win11PartitionGuid: "{\(win11Guid.lowercased())}",
            winEspPartitionGuid: winEspGuid,
            asiWinTmpPartitionGuid: tmpGuid,
            asiWinStubPartitionGuid: stubGuid,
            identity: id15
        )
        let jsonStr = try Phase2DeployGenerator.renderDeployManifestJSON(manifest)
        let decoded = try Phase2DeployGenerator.decodeDeployManifest(from: Data(jsonStr.utf8))

        #expect(decoded.win11PartitionGuid == win11Guid)
        #expect(decoded.winEspPartitionGuid == winEspGuid)
        #expect(decoded.asiWinTmpPartitionGuid == tmpGuid)
        #expect(decoded.asiWinStubPartitionGuid == stubGuid)
        #expect(decoded.boardModel == "Mac14,15")
        #expect(decoded.boardId == "j415")
        #expect(decoded.editionIndex == 6)
        #expect(decoded.adminUser == "NikitaAdmin")
        #expect(decoded.timezone == "Russian Standard Time")
        #expect(decoded.hostRamGiB == 24)
        #expect(decoded.ramGiB > 23.0)
        #expect(decoded.screenWidth == 2880)
        #expect(decoded.screenHeight == 1864)
        #expect(decoded.speakerCount == 6)
        #expect(decoded.winFlagsHex == BootSecurityProfile.gamingPerformance.canonicalM4WinFlagsHex)
        #expect(decoded.tpmtFirmwareName == "tpmtfw-j415.bin")
        #expect(decoded.wlanBoardCodename == "snake")
        #expect(decoded.wlanAntennaSku == "X3")

        // Validate generated Phase-2 WinPE script contains every mandatory safety & deployment step
        let ps1 = Phase2DeployGenerator.renderPhase2WinPEDeployScript(manifest: decoded)
        #expect(ps1.contains("expectedWin11Guid"))
        #expect(ps1.contains("format fs=ntfs quick unit=4096 label=\"WIN11\""))
        #expect(ps1.contains("dism.exe /Apply-Image"))
        #expect(ps1.contains("Invoke-AsiWinPatchSpecializeXml"))
        #expect(ps1.contains("AsiWinTestCert.cer"))
        #expect(ps1.contains("dism.exe /Image:W:\\ /Add-Driver"))
        #expect(ps1.contains("AppleAgxVkIcd.dll"))
        #expect(ps1.contains("Windows\\System32\\drivers\\brcm"))
        #expect(ps1.contains("isp-setfile-j413.bin"))
        #expect(ps1.contains("Unattend.xml"))
        #expect(ps1.contains("Windows 11 ARM64 (AsiWin Thin-EL2 Gaming)"))
        #expect(ps1.contains("Windows 11 ARM64 (AsiWin Thin-EL2 Fallback)"))
        #expect(ps1.contains("hypervisorlaunchtype off"))
        #expect(ps1.contains("S:\\m1n1\\boot.bin"))
        #expect(ps1.contains("Windows 11 ARM64 (AsiWin Safe Mode + EMS)"))
        #expect(ps1.contains("AsiWin Rescue WinPE"))
        #expect(ps1.contains("chkdsk.exe W: /f /x"))
        #expect(ps1.contains("DirtyBitSet"))
        #expect(!ps1.contains("NOT Dirty"))
        #expect(ps1.contains("wpeutil.exe reboot"))

        // Validate generated startnet.cmd launches live VLink agent if present and guards WinPE-PowerShell cleanly
        let startnet = Phase2DeployGenerator.renderWinPEStartnetCmd()
        #expect(startnet.contains("wpeinit"))
        #expect(startnet.contains("if exist \"X:\\AsiWin\\AsiWinAgent.exe\""))
        #expect(startnet.contains("start \"\" /B X:\\AsiWin\\AsiWinAgent.exe --console"))
        #expect(startnet.contains("PS_EXE"))
        #expect(startnet.contains("ASIWIN_DEPLOY.json"))

        // Validate raw macOS Preboot ISP setfiles (isp_1921_01XX.dat / isp_1922_02XX.dat) discovery & T8112 alias staging
        let fmRaw = FileManager.default
        let rawTmp = fmRaw.temporaryDirectory.appendingPathComponent("asiwin-raw-isp-\(UUID().uuidString)", isDirectory: true)
        defer { try? fmRaw.removeItem(at: rawTmp) }
        let rawIspDir = rawTmp.appendingPathComponent("preboot/usr/standalone/firmware/isp", isDirectory: true)
        try fmRaw.createDirectory(at: rawIspDir, withIntermediateDirectories: true)
        try Data("RAW_J413_CISP".utf8).write(to: rawIspDir.appendingPathComponent("isp_1921_01XX.dat"))
        try Data("RAW_J415_CISP".utf8).write(to: rawIspDir.appendingPathComponent("isp_1922_02XX.dat"))
        let rawOut15 = rawTmp.appendingPathComponent("out-j415", isDirectory: true)
        let rawManifest15 = try VendorFirmwareExtractor.extractLocalVendorFirmware(
            identity: id15,
            to: rawOut15,
            searchRoots: [rawTmp.appendingPathComponent("preboot", isDirectory: true)],
            dryRun: false
        )
        #expect(rawManifest15.files.contains { $0.stagedRelativePath == "AppleFirmware/isp/isp-setfile-j415.bin" })
        #expect(try String(contentsOf: rawOut15.appendingPathComponent("AppleFirmware/isp/isp-setfile-j413.bin"), encoding: .utf8) == "RAW_J415_CISP")
        #expect(try String(contentsOf: rawOut15.appendingPathComponent("AppleFirmware/isp/raw/isp_1922_02XX.dat"), encoding: .utf8) == "RAW_J415_CISP")

        // Validate Unattend.xml parses as strictly valid XML
        let unattend = Phase2DeployGenerator.renderUnattendXml(manifest: decoded)
        let unattendDoc = try XMLDocument(xmlString: unattend, options: [])
        #expect(unattendDoc.rootElement()?.name == "unattend")
        #expect(unattend.contains("<Name>NikitaAdmin</Name>"))
        #expect(unattend.contains("<TimeZone>Russian Standard Time</TimeZone>"))

        // Parse diskutil info GPT UUID
        let sampleDiskutilInfo = """
           Volume Name:               ASIWIN_TMP
           Partition Type:            Microsoft Basic Data
           Disk / Partition UUID:     \(tmpGuid)
        """
        #expect(Phase2DeployGenerator.parseGptPartitionGuid(fromDiskutilInfo: sampleDiskutilInfo) == tmpGuid)

        // StagingReclaimManager GPT GUID safety verification!
        let protectedGuids: Set<String> = [win11Guid, winEspGuid, stubGuid]
        let validStaging = StagingPartitionInfo(
            deviceIdentifier: "disk0s4",
            physicalDisk: "disk0",
            volumeName: "ASIWIN_TMP",
            mountPoint: "/Volumes/ASIWIN_TMP",
            sizeBytes: 8 * gib,
            apfsPhysicalStore: "disk0s2",
            partitionGuid: tmpGuid,
            installStatePresent: true,
            completionMarkerPresent: true,
            launchAgentInstalled: true
        )

        // 1. Exact matching GUID + completion marker -> SAFE
        let passCheck = StagingReclaimManager.verifySafeReclaimTarget(
            staging: validStaging,
            expectedStagingGuid: tmpGuid,
            protectedGuids: protectedGuids,
            requireCompletionMarker: true
        )
        #expect(passCheck.isSafeToReclaim)
        #expect(passCheck.verifiedGuid == tmpGuid)

        // 2. Missing completion marker in auto mode -> DEFER (not safe yet)
        let noMarkerStaging = StagingPartitionInfo(
            deviceIdentifier: "disk0s4",
            physicalDisk: "disk0",
            volumeName: "ASIWIN_TMP",
            sizeBytes: 8 * gib,
            apfsPhysicalStore: "disk0s2",
            partitionGuid: tmpGuid,
            completionMarkerPresent: false
        )
        #expect(!StagingReclaimManager.verifySafeReclaimTarget(
            staging: noMarkerStaging,
            expectedStagingGuid: tmpGuid,
            protectedGuids: protectedGuids,
            requireCompletionMarker: true
        ).isSafeToReclaim)

        // 3. Mismatched GPT GUID -> REFUSED!
        let wrongGuidStaging = StagingPartitionInfo(
            deviceIdentifier: "disk0s4",
            physicalDisk: "disk0",
            volumeName: "ASIWIN_TMP",
            sizeBytes: 8 * gib,
            apfsPhysicalStore: "disk0s2",
            partitionGuid: "99999999-9999-9999-9999-999999999999",
            completionMarkerPresent: true
        )
        #expect(!StagingReclaimManager.verifySafeReclaimTarget(
            staging: wrongGuidStaging,
            expectedStagingGuid: tmpGuid,
            protectedGuids: protectedGuids,
            requireCompletionMarker: true
        ).isSafeToReclaim)

        // 4. Protected GUID collision (e.g. WIN11 or AsiWin Stub GUID) -> REFUSED even if label spoofed!
        for forbiddenGuid in [win11Guid, winEspGuid, stubGuid] {
            let spoofed = StagingPartitionInfo(
                deviceIdentifier: "disk0s4",
                physicalDisk: "disk0",
                volumeName: "ASIWIN_TMP",
                sizeBytes: 8 * gib,
                apfsPhysicalStore: "disk0s2",
                partitionGuid: forbiddenGuid,
                completionMarkerPresent: true
            )
            #expect(!StagingReclaimManager.verifySafeReclaimTarget(
                staging: spoofed,
                expectedStagingGuid: nil,
                protectedGuids: protectedGuids,
                requireCompletionMarker: false
            ).isSafeToReclaim)
            let eraseCmd = PlannedCommand(stage: .partition, description: "erase", executable: "/usr/sbin/diskutil", arguments: ["eraseVolume", "free", "none", "disk0s4"], requiresRoot: true, destructive: true)
            #expect(!SafetyPolicy.validateReclaimCommandSafety(eraseCmd, staging: spoofed, expectedStagingGuid: tmpGuid, protectedGuids: protectedGuids))
        }

        // 5. Protected volume names (AsiWin / WIN11 / WINESP / Macintosh HD / Recovery) -> REFUSED!
        for protectedName in ["AsiWin", "WIN11", "WINESP", "Macintosh HD", "Recovery"] {
            let badLabel = StagingPartitionInfo(
                deviceIdentifier: "disk0s7",
                physicalDisk: "disk0",
                volumeName: protectedName,
                sizeBytes: 2_560 * mib,
                apfsPhysicalStore: "disk0s2",
                partitionGuid: tmpGuid,
                completionMarkerPresent: true
            )
            #expect(!StagingReclaimManager.verifySafeReclaimTarget(
                staging: badLabel,
                expectedStagingGuid: tmpGuid,
                protectedGuids: protectedGuids,
                requireCompletionMarker: false
            ).isSafeToReclaim)
        }

        // 6. Reclaim script verifies GUID, protects AsiWin, has zero python3, and passes bash -n
        let reclaimSh = StagingReclaimManager.renderReclaimScript(
            apfsPhysicalStore: "disk0s2",
            launchAgentPlistPath: "/tmp/reclaim.plist",
            logPath: "/tmp/reclaim.log",
            expectedStagingGuid: tmpGuid
        )
        #expect(reclaimSh.contains("EXPECTED_STAGING_GUID=\"\(tmpGuid)\""))
        #expect(reclaimSh.contains("AsiWin"))
        #expect(reclaimSh.contains("ASIWIN_DEPLOY.json"))
        #expect(!reclaimSh.contains("python3"))
        let tmpSh = FileManager.default.temporaryDirectory.appendingPathComponent("asiwin-reclaim-guid-\(UUID().uuidString).sh")
        try reclaimSh.write(to: tmpSh, atomically: true, encoding: .utf8)
        defer { try? FileManager.default.removeItem(at: tmpSh) }
        let syn = HardwareInspector.runReadOnlyCommand("/bin/bash", arguments: ["-n", tmpSh.path])
        #expect(syn.exitCode == 0, "GUID reclaim script failed bash -n: \(syn.stderr)")
    }

    @Test("All 8 signed drivers (incl. standalone AppleBt bundle), embedded DMG resources, asiwin_diag staging, and BCM4387C2 BT aliases")
    func wave24DriverDiscoveryAndBtFirmwareAliases() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-wave4-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        let bundleRoot = tmp.appendingPathComponent("AsiWin-M2-Installer", isDirectory: true)
        let appURL = bundleRoot.appendingPathComponent("AsiWin Installer.app", isDirectory: true)
        let imagesDir = bundleRoot.appendingPathComponent("images", isDirectory: true)
        let driversDir = bundleRoot.appendingPathComponent("wdk-signed", isDirectory: true)
        let toolsDir = bundleRoot.appendingPathComponent("tools", isDirectory: true)
        for d in [appURL, imagesDir, driversDir, toolsDir] {
            try fm.createDirectory(at: d, withIntermediateDirectories: true)
        }

        // Valid 16 KiB-aligned ASIBOOT0 stub
        var bootBytes = Data(repeating: 0, count: 32768)
        let hdrOff = 16384
        bootBytes.replaceSubrange(hdrOff..<(hdrOff + 8), with: Data("ASIBOOT0".utf8))
        bootBytes[hdrOff + 8] = 0x01
        bootBytes[hdrOff + 10] = 0xA0
        bootBytes.replaceSubrange((hdrOff + 20)..<(hdrOff + 25), with: Data("t8112".utf8))
        try bootBytes.write(to: imagesDir.appendingPathComponent("asiwin-t8112-boot.bin"))

        // All 10 standalone signed driver bundles (incl. AppleBt, AppleMedia + AppleMediaMft.dll, AppleAne)
        #expect(AssetInventory.expectedSignedDriverCount == 10)
        #expect(AssetInventory.expectedSignedDriverBundles == [
            "AppleAgx", "AppleAne", "AppleAns", "AppleAudio", "AppleBt",
            "AppleCamera", "AppleInput", "AppleMedia", "ApplePower", "AppleWlanBt"
        ])
        for name in AssetInventory.expectedSignedDriverBundles {
            let sub = driversDir.appendingPathComponent(name, isDirectory: true)
            try fm.createDirectory(at: sub, withIntermediateDirectories: true)
            try Data("sys".utf8).write(to: sub.appendingPathComponent("\(name).sys"))
            try Data("inf".utf8).write(to: sub.appendingPathComponent("\(name).inf"))
            try Data("cat".utf8).write(to: sub.appendingPathComponent("\(name.lowercased()).cat"))
            if name == "AppleMedia" {
                try Data("mft-dll".utf8).write(to: sub.appendingPathComponent("AppleMediaMft.dll"))
            }
        }
        try Data("cert".utf8).write(to: driversDir.appendingPathComponent("AsiWinTestCert.cer"))
        try Data("{\"package_count\":10}".utf8).write(to: driversDir.appendingPathComponent("wdk_build_manifest.json"))
        try Data("diag".utf8).write(to: toolsDir.appendingPathComponent("asiwin_diag.exe"))

        let m2Hw = HardwareSnapshot(
            modelIdentifier: "Mac14,2",
            serialNumber: "WAVE4TEST",
            cpuBrand: "Apple M2",
            architecture: "arm64",
            ramBytes: 16 * gib,
            macOSVersion: "15.2",
            macOSBuild: "24C101",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: makeContainer(totalGiB: 500, freeGiB: 200),
            wimlibPath: nil,
            qemuImgPath: nil
        )

        let emptyVols = tmp.appendingPathComponent("EmptyVols", isDirectory: true)
        try fm.createDirectory(at: emptyVols, withIntermediateDirectories: true)

        let inv = ImageInspector.discoverAssets(
            hardware: m2Hw,
            customRepoRoot: nil,
            bundleURL: appURL,
            volumesRoot: emptyVols,
            includeSystemFallbacks: false
        )
        #expect(inv.bootBinValid)
        #expect(inv.signedDriverCount == 10)
        #expect(inv.signedInfCount == 10)
        #expect(inv.signedDriverNames == AssetInventory.expectedSignedDriverBundles)
        #expect(inv.appleBtInfPresent)
        #expect(inv.appleBtBundlePresent)
        #expect(inv.appleMediaMftPresent)
        #expect(inv.appleAneBundlePresent)
        #expect(inv.hasCompleteDriverSet)
        #expect(inv.missingExpectedDriverBundles.isEmpty)
        #expect(inv.asiwinDiagPath == toolsDir.appendingPathComponent("asiwin_diag.exe").standardizedFileURL.path)

        let checks = SafetyPolicy.evaluatePreflight(
            hardware: m2Hw,
            image: nil,
            plan: nil,
            assets: inv,
            options: InstallOptions()
        )
        let bootCheck = try #require(checks.first(where: { $0.id == "boot_assets" }))
        #expect(bootCheck.severity == .pass)
        #expect(bootCheck.detail.contains("10/10"))
        #expect(bootCheck.detail.contains("AppleBt.sys/AppleBt.inf"))
        #expect(bootCheck.detail.contains("AppleMediaMft.dll"))
        #expect(bootCheck.detail.contains("AppleAne"))

        // Missing standalone AppleBt.sys must be caught as incomplete (7/8, warning naming AppleBt)
        let incompleteRoot = tmp.appendingPathComponent("IncompleteBundle", isDirectory: true)
        let incompleteApp = incompleteRoot.appendingPathComponent("AsiWin Installer.app", isDirectory: true)
        let incompleteImages = incompleteRoot.appendingPathComponent("images", isDirectory: true)
        let incompleteDrivers = incompleteRoot.appendingPathComponent("wdk-signed", isDirectory: true)
        for d in [incompleteApp, incompleteImages, incompleteDrivers] {
            try fm.createDirectory(at: d, withIntermediateDirectories: true)
        }
        try bootBytes.write(to: incompleteImages.appendingPathComponent("asiwin-t8112-boot.bin"))
        for name in AssetInventory.expectedSignedDriverBundles where name != "AppleBt" {
            let sub = incompleteDrivers.appendingPathComponent(name, isDirectory: true)
            try fm.createDirectory(at: sub, withIntermediateDirectories: true)
            try Data("sys".utf8).write(to: sub.appendingPathComponent("\(name).sys"))
            try Data("inf".utf8).write(to: sub.appendingPathComponent("\(name).inf"))
            try Data("cat".utf8).write(to: sub.appendingPathComponent("\(name.lowercased()).cat"))
        }
        // Create AppleBt folder missing AppleBt.sys to verify strict .sys+.inf+.cat check
        let brokenBt = incompleteDrivers.appendingPathComponent("AppleBt", isDirectory: true)
        try fm.createDirectory(at: brokenBt, withIntermediateDirectories: true)
        try Data("bt-inf".utf8).write(to: brokenBt.appendingPathComponent("AppleBt.inf"))
        try Data("bt-cat".utf8).write(to: brokenBt.appendingPathComponent("applebt.cat"))

        let incompleteInv = ImageInspector.discoverAssets(
            hardware: m2Hw,
            customRepoRoot: nil,
            bundleURL: incompleteApp,
            volumesRoot: emptyVols,
            includeSystemFallbacks: false
        )
        #expect(incompleteInv.signedDriverCount == 9)
        #expect(!incompleteInv.appleBtBundlePresent)
        #expect(!incompleteInv.hasCompleteDriverSet)
        #expect(incompleteInv.missingExpectedDriverBundles == ["AppleBt"])
        let incompleteChecks = SafetyPolicy.evaluatePreflight(
            hardware: m2Hw,
            image: nil,
            plan: nil,
            assets: incompleteInv,
            options: InstallOptions()
        )
        let incompleteBootCheck = try #require(incompleteChecks.first(where: { $0.id == "boot_assets" }))
        #expect(incompleteBootCheck.severity == .warning)
        #expect(incompleteBootCheck.title.contains("9/10"))
        #expect(incompleteBootCheck.detail.contains("AppleBt"))

        // Universal standalone DMG .app: embedded Contents/Resources/wdk-signed discovered with NO sibling or /Volumes/w11-dev
        let dmgAppURL = tmp.appendingPathComponent("Applications/AsiWin Installer.app", isDirectory: true)
        let embeddedDrivers = dmgAppURL.appendingPathComponent("Contents/Resources/wdk-signed", isDirectory: true)
        let embeddedHelpers = dmgAppURL.appendingPathComponent("Contents/Resources/helpers", isDirectory: true)
        try fm.createDirectory(at: embeddedDrivers, withIntermediateDirectories: true)
        try fm.createDirectory(at: embeddedHelpers, withIntermediateDirectories: true)
        for name in AssetInventory.expectedSignedDriverBundles {
            let sub = embeddedDrivers.appendingPathComponent(name, isDirectory: true)
            try fm.createDirectory(at: sub, withIntermediateDirectories: true)
            try Data("sys".utf8).write(to: sub.appendingPathComponent("\(name).sys"))
            try Data("inf".utf8).write(to: sub.appendingPathComponent("\(name).inf"))
            try Data("cat".utf8).write(to: sub.appendingPathComponent("\(name.lowercased()).cat"))
        }
        try Data("# guard".utf8).write(to: embeddedHelpers.appendingPathComponent("harden_windows_update.ps1"))
        let embeddedInv = ImageInspector.discoverAssets(
            hardware: m2Hw,
            customRepoRoot: nil,
            bundleURL: dmgAppURL,
            volumesRoot: emptyVols,
            includeSystemFallbacks: false
        )
        #expect(embeddedInv.signedDriversDir == embeddedDrivers.standardizedFileURL.path)
        #expect(embeddedInv.signedDriverCount == 10)
        #expect(embeddedInv.appleBtBundlePresent)
        #expect(embeddedInv.appleAneBundlePresent)
        #expect(embeddedInv.hasCompleteDriverSet)
        #expect(embeddedInv.bootGuardScriptPath == embeddedHelpers.appendingPathComponent("harden_windows_update.ps1").standardizedFileURL.path)

        // Backward-compatible Codable decode of legacy AssetInventory JSON (without signedDriverNames / new M2e fields)
        let legacyJson8 = """
        {"bootBinValid":true,"bootBinSummary":"OK","signedDriverCount":8,"vulkanIcdPresent":true}
        """.data(using: .utf8)!
        let decodedLegacy8 = try JSONDecoder().decode(AssetInventory.self, from: legacyJson8)
        #expect(decodedLegacy8.signedDriverCount == 8)
        #expect(decodedLegacy8.signedDriverNames.isEmpty)
        #expect(!decodedLegacy8.appleBtBundlePresent)
        #expect(!decodedLegacy8.appleMediaMftPresent)
        #expect(!decodedLegacy8.appleAgxWddmPresent)
        #expect(!decodedLegacy8.hasCompleteDriverSet)

        let legacyJson10 = """
        {"bootBinValid":true,"bootBinSummary":"OK","signedDriverCount":10,"vulkanIcdPresent":true}
        """.data(using: .utf8)!
        let decodedLegacy10 = try JSONDecoder().decode(AssetInventory.self, from: legacyJson10)
        #expect(decodedLegacy10.signedDriverCount == 10)
        #expect(decodedLegacy10.hasCompleteDriverSet)

        // Plan must stage asiwin_diag.exe cleanly and pass SafetyPolicy
        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: makeContainer(totalGiB: 500, freeGiB: 200), requestedWinGiB: nil, autoSelect: true))
        let cmds = SafetyPolicy.buildExecutionPlan(hardware: m2Hw, image: nil, plan: plan, assets: inv, options: InstallOptions())
        #expect(cmds.contains { $0.arguments.contains("/Volumes/ASIWIN_TMP/AsiWinStaging/Tools/asiwin_diag.exe") })
        for cmd in cmds {
            #expect(SafetyPolicy.validateCommandSafety(cmd), "Wave 4 command failed SafetyPolicy: \(cmd.renderedCommandLine)")
        }

        // Phase-2 WinPE script stages AsiWinAgent.exe, asiwin_diag.exe, boot.bin, and AppleWlanBt\firmware\brcm
        let manifest = Phase2DeployGenerator.makeDeployManifest(hardware: m2Hw, image: nil, options: InstallOptions())
        let ps1 = Phase2DeployGenerator.renderPhase2WinPEDeployScript(manifest: manifest)
        #expect(ps1.contains("AppleWlanBt\\firmware\\brcm"))
        #expect(ps1.contains("AppleBt\\AppleBt.inf"))
        #expect(ps1.contains("W:\\AsiWin\\AsiWinAgent.exe"))
        #expect(ps1.contains("W:\\AsiWin\\asiwin_diag.exe"))

        // VendorFirmwareExtractor emits BCM4387C2 BT aliases probed by AppleBt (apple_bt_pcie.c)
        let fwRoot = tmp.appendingPathComponent("fw-root", isDirectory: true)
        let btDir = fwRoot.appendingPathComponent("bluetooth", isDirectory: true)
        try fm.createDirectory(at: btDir, withIntermediateDirectories: true)
        try Data("BTFW".utf8).write(to: btDir.appendingPathComponent("bcm4387c2_snake.bin"))
        try Data("BTPTB".utf8).write(to: btDir.appendingPathComponent("brcmbt4387c2-apple,snake-X3.ptb"))
        let fwOut = tmp.appendingPathComponent("fw-out", isDirectory: true)
        let id15 = IODeviceTreeIdentity(hwModel: "Mac14,15", boardId: "j415", wlanBoardCodename: "snake", antennaSku: "X3")
        _ = try VendorFirmwareExtractor.extractLocalVendorFirmware(identity: id15, to: fwOut, searchRoots: [fwRoot], dryRun: false)
        #expect(fm.fileExists(atPath: fwOut.appendingPathComponent("brcm/brcmbt4387c2-apple,hokkaido-u.bin").path))
        #expect(fm.fileExists(atPath: fwOut.appendingPathComponent("brcm/brcmbt4387c2-apple,hokkaido-u.ptb").path))
        #expect(fm.fileExists(atPath: fwOut.appendingPathComponent("brcm/brcmfmac4387c2-pcie.ptb").path))

        // Live dev volume check when /Volumes/w11-dev/drivers-build/wdk-signed is mounted
        let liveWdk = "/Volumes/w11-dev/drivers-build/wdk-signed"
        if fm.fileExists(atPath: liveWdk) {
            let liveInv = ImageInspector.discoverAssets(
                hardware: m2Hw,
                customRepoRoot: nil,
                bundleURL: tmp.appendingPathComponent("NoSibling.app"),
                volumesRoot: emptyVols,
                includeSystemFallbacks: true
            )
            #expect(liveInv.signedDriverCount >= 8)
            #expect(liveInv.signedInfCount >= 8)
            #expect(liveInv.appleBtBundlePresent)
            #expect(liveInv.appleBtInfPresent)
            #expect(liveInv.hasCompleteDriverSet)
            #expect(liveInv.missingExpectedDriverBundles.isEmpty)
            for expected in AssetInventory.expectedSignedDriverBundles {
                #expect(liveInv.signedDriverNames.contains(expected), "Missing live signed driver bundle: \(expected)")
            }
        }
    }

    // MARK: - 25. M4 Readiness: BCM4388 Compatibility Bug & Mac16,1..13 / Mac16,9 SKUs

    @Test("VendorFirmwareExtractor prioritizes PCI device-id/IOName (BCM4388 0x4434) over misleading bcm4387 compatible string and extracts M4 firmware + trackpad/camera blobs")
    func bcm4388ExtractionDespiteBcm4387Compatible() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-m4-fw-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        // Live Mac16,5 IODT/IOService pattern: compatible says "wlan-pcie,bcm4387" even though PCI is 14e4:4434 (BCM4388)
        let mockIoregMac16_5 = """
        +-o Root <class IORegistryEntry>
          "model" = <"Mac16,5">
          "compatible" = <"J616cAP","Mac16,5","AppleARM">
          +-o wlan@00000000
            "compatible" = <"wlan-pcie,bcm4387","wlan-pcie,bcm">
            "name" = <"wlan">
          +-o wlan@0
            "IOName" = "pci14e4,4434"
            "device-id" = <34440000>
            "subsystem-id" = <88430000>
            "compatible" = <"wlan-pcie,bcm4387","wlan-pcie,bcm">
          +-o bt-config
            "module-instance" = <"hostomel">
            "wifi-antenna-sku-info" = <01000000000000005833000000000000>
        """
        let id165 = VendorFirmwareExtractor.parseIODeviceTree(ioregOutput: mockIoregMac16_5)
        #expect(id165.hwModel == "Mac16,5")
        #expect(id165.boardId == "j616")
        #expect(id165.wifiChipSubdir == "C-4388__s-C2")
        #expect(id165.chipFamilyTag == "4388c2")
        #expect(id165.wlanBoardCodename == "hostomel")
        #expect(id165.antennaSku == "X3")
        #expect(id165.canonicalWifiPrefix == "brcmfmac4388c2-pcie.apple,hostomel-X3")
        #expect(id165.canonicalBtPrefix == "brcmbt4388c2-apple,hostomel-X3")
        #expect(id165.tpmtFirmwareFileName == "tpmtfw-j616.bin")
        #expect(id165.ispSetfileName == "isp-setfile-j616.bin")

        // M4 MacBook Air 13" (Mac16,12 / J613) with apple,brcm-chip = 4388 and misleading compatible
        let mockIoregMac16_12 = """
        +-o Root <class IORegistryEntry>
          "model" = <"Mac16,12">
          "compatible" = <"J713AP","Mac16,12","AppleARM">
          +-o wlan@0
            "compatible" = <"wlan-pcie,bcm4387","wlan-pcie,bcm">
            "apple,brcm-chip" = "4388"
            "module-instance" = <"bali">
            "wifi-antenna-sku-info" = <01000000000000005830000000000000>
        """
        let id1612 = VendorFirmwareExtractor.parseIODeviceTree(ioregOutput: mockIoregMac16_12)
        #expect(id1612.boardId == "j713")
        #expect(id1612.wifiChipSubdir == "C-4388__s-C2")
        #expect(id1612.canonicalWifiPrefix == "brcmfmac4388c2-pcie.apple,bali-X0")
        #expect(id1612.tpmtFirmwareFileName == "tpmtfw-j713.bin")

        // Build mock local firmware directories with 4387 distractor + real 4388 C2 Wi-Fi, BT, Trackpad & Camera ISP
        let wrong4387Dir = tmp.appendingPathComponent("usr/share/firmware/wifi/C-4387__s-C2", isDirectory: true)
        let wifi4388Dir = tmp.appendingPathComponent("usr/share/firmware/wifi/C-4388__s-C2", isDirectory: true)
        let btDir = tmp.appendingPathComponent("usr/share/firmware/bluetooth", isDirectory: true)
        let prebootFwDir = tmp.appendingPathComponent("System/Volumes/Preboot/UUID-M4/usr/standalone/firmware", isDirectory: true)
        let prebootIspDir = tmp.appendingPathComponent("System/Volumes/Preboot/UUID-M4/restore/Firmware/isp_bni", isDirectory: true)
        for d in [wrong4387Dir, wifi4388Dir, btDir, prebootFwDir, prebootIspDir] {
            try fm.createDirectory(at: d, withIntermediateDirectories: true)
        }

        // Distractor 4387 blobs must NOT win over 4388
        try Data("WRONG_4387_TRX".utf8).write(to: wrong4387Dir.appendingPathComponent("hostomel-X3.trx"))
        try Data("WRONG_4387_NVRAM".utf8).write(to: wrong4387Dir.appendingPathComponent("P-hostomel-X3_M-WLMT_V-u__m-4.9.txt"))

        // Real M4 4388 C2 Wi-Fi + BT + Trackpad + Camera blobs
        try Data("HOSTOMEL_4388_TRX".utf8).write(to: wifi4388Dir.appendingPathComponent("hostomel.trx"))
        try Data("HOSTOMEL_4388_NVRAM".utf8).write(to: wifi4388Dir.appendingPathComponent("P-hostomel-X3_M-WLMT_V-u__m-4.9.txt"))
        try Data("HOSTOMEL_4388_CLMB".utf8).write(to: wifi4388Dir.appendingPathComponent("hostomel-X3.clmb"))
        try Data("HOSTOMEL_4388_TXCB".utf8).write(to: wifi4388Dir.appendingPathComponent("hostomel-X3.txcb"))
        try Data("BALI_4388_TRX".utf8).write(to: wifi4388Dir.appendingPathComponent("bali-X0.trx"))
        try Data("BALI_4388_NVRAM".utf8).write(to: wifi4388Dir.appendingPathComponent("P-bali-X0_M-WLMT.txt"))

        try Data("BT_4388_HOSTOMEL_BIN".utf8).write(to: btDir.appendingPathComponent("BCM4388C2_26.1_PCIE_macOS_Willamette_Hostomel_AMKOR_B0.bin"))
        try Data("BT_4388_HOSTOMEL_PTB".utf8).write(to: btDir.appendingPathComponent("BCM4388C2_Final_PCIE_macOS_Willamette_Hostomel_AMKOR_B0.ptb"))

        try Data("TPMT_J616".utf8).write(to: prebootFwDir.appendingPathComponent("tpmtfw-j616.bin"))
        try Data("TPMT_J613".utf8).write(to: prebootFwDir.appendingPathComponent("tpmtfw-j613.bin"))
        try Data("TPMT_J614".utf8).write(to: prebootFwDir.appendingPathComponent("tpmtfw-j614.bin"))
        try Data("ISP_FW_T6041".utf8).write(to: prebootIspDir.appendingPathComponent("adc-t6041-isp.im4p"))
        try Data("ISP_SET_J616".utf8).write(to: prebootIspDir.appendingPathComponent("isp-setfile-j616.bin"))
        try Data("ISP_SET_J613".utf8).write(to: prebootIspDir.appendingPathComponent("isp-setfile-j613.bin"))

        let searchRoots = [
            tmp.appendingPathComponent("usr/share/firmware/wifi", isDirectory: true),
            btDir,
            tmp.appendingPathComponent("System/Volumes/Preboot", isDirectory: true)
        ]

        // Extract Mac16,5 (J616 / hostomel)
        let out165 = tmp.appendingPathComponent("stage-j616", isDirectory: true)
        let m165 = try VendorFirmwareExtractor.extractLocalVendorFirmware(identity: id165, to: out165, searchRoots: searchRoots, dryRun: false)
        #expect(m165.extractedLocally)
        #expect(try String(contentsOf: out165.appendingPathComponent("brcm/brcmfmac4388c2-pcie.apple,hostomel-X3.bin"), encoding: .utf8) == "HOSTOMEL_4388_TRX")
        #expect(try String(contentsOf: out165.appendingPathComponent("brcm/brcmfmac4388c2-pcie.apple,hostomel-X3.txt"), encoding: .utf8) == "HOSTOMEL_4388_NVRAM")
        #expect(try String(contentsOf: out165.appendingPathComponent("brcm/brcmfmac4388c2-pcie.bin"), encoding: .utf8) == "HOSTOMEL_4388_TRX")
        #expect(try String(contentsOf: out165.appendingPathComponent("brcm/brcmbt4388c2-apple,hostomel-X3.bin"), encoding: .utf8) == "BT_4388_HOSTOMEL_BIN")
        #expect(try String(contentsOf: out165.appendingPathComponent("brcm/brcmbt4388c2-apple,hostomel-X3.ptb"), encoding: .utf8) == "BT_4388_HOSTOMEL_PTB")
        #expect(try String(contentsOf: out165.appendingPathComponent("brcm/brcmbt4388c2-apple,hostomel-u.bin"), encoding: .utf8) == "BT_4388_HOSTOMEL_BIN")
        #expect(try String(contentsOf: out165.appendingPathComponent("j616-vendorfw/tpmtfw-j616.bin"), encoding: .utf8) == "TPMT_J616")
        #expect(fm.fileExists(atPath: out165.appendingPathComponent("AppleFirmware/isp/isp-fw.bin").path))
        #expect(fm.fileExists(atPath: out165.appendingPathComponent("AppleFirmware/isp/isp-setfile-j616.bin").path))

        // Extract Mac16,12 (J713 / J613 fallback + isp-setfile-j613.bin alias)
        let out1612 = tmp.appendingPathComponent("stage-j713", isDirectory: true)
        _ = try VendorFirmwareExtractor.extractLocalVendorFirmware(identity: id1612, to: out1612, searchRoots: searchRoots, dryRun: false)
        #expect(try String(contentsOf: out1612.appendingPathComponent("brcm/brcmfmac4388c2-pcie.apple,bali-X0.bin"), encoding: .utf8) == "BALI_4388_TRX")
        #expect(try String(contentsOf: out1612.appendingPathComponent("j713-vendorfw/tpmtfw-j713.bin"), encoding: .utf8) == "TPMT_J613")
        #expect(try String(contentsOf: out1612.appendingPathComponent("j713-vendorfw/tpmtfw-j613.bin"), encoding: .utf8) == "TPMT_J613")
        #expect(fm.fileExists(atPath: out1612.appendingPathComponent("AppleFirmware/isp/isp-setfile-j613.bin").path))

        // Extract Mac16,6 (J614 -> tpmtfw-j614.bin + isp-setfile-j616.bin compatibility alias)
        let id166 = IODeviceTreeIdentity(hwModel: "Mac16,6", boardId: "j614", wlanBoardCodename: "hostomel", antennaSku: "X2", wifiChipSubdir: "C-4388__s-C2")
        let out166 = tmp.appendingPathComponent("stage-j614", isDirectory: true)
        _ = try VendorFirmwareExtractor.extractLocalVendorFirmware(identity: id166, to: out166, searchRoots: searchRoots, dryRun: false)
        #expect(try String(contentsOf: out166.appendingPathComponent("j614-vendorfw/tpmtfw-j614.bin"), encoding: .utf8) == "TPMT_J614")
        #expect(fm.fileExists(atPath: out166.appendingPathComponent("AppleFirmware/isp/isp-setfile-j616.bin").path))
    }

    @Test("HardwareInspector maps Mac16,9 (Mac Studio M4 Max) and all Mac16,1..13 SKUs to T8132/T6040/T6041 and board profiles")
    func hardwareInspectorMac16SkuAndMac16_9Mapping() {
        let expectedSkus: [(model: String, cpu: String, soc: String, board: String, codename: String)] = [
            ("Mac16,1",  "Apple M4",     "t8132", "j604", "bali"),
            ("Mac16,2",  "Apple M4",     "t8132", "j623", "kyiv"),
            ("Mac16,3",  "Apple M4",     "t8132", "j624", "kyiv"),
            ("Mac16,5",  "Apple M4 Max", "t6041", "j616", "hostomel"),
            ("Mac16,6",  "Apple M4 Max", "t6041", "j614", "hostomel"),
            ("Mac16,7",  "Apple M4 Pro", "t6040", "j616", "hostomel"),
            ("Mac16,8",  "Apple M4 Pro", "t6040", "j614", "hostomel"),
            ("Mac16,9",  "Apple M4 Max", "t6041", "j575", "kaikoura"),
            ("Mac16,10", "Apple M4",     "t8132", "j773", "kahului"),
            ("Mac16,11", "Apple M4 Pro", "t6040", "j773", "kahului"),
            ("Mac16,12", "Apple M4",     "t8132", "j713", "bali"),
            ("Mac16,13", "Apple M4",     "t8132", "j715", "kos"),
        ]

        for sku in expectedSkus {
            let soc = HardwareInspector.mapSoCProfile(modelIdentifier: sku.model, cpuBrand: sku.cpu)
            #expect(soc.socId == sku.soc, "Unexpected SoC for \(sku.model)")
            #expect(soc.wifiChip == "bcm4388c2", "Unexpected Wi-Fi chip for \(sku.model)")
            #expect(soc.supported)

            let board = HardwareInspector.resolveBoardProfile(modelIdentifier: sku.model)
            #expect(board.boardId == sku.board, "Unexpected boardId for \(sku.model)")
            #expect(board.boardId != "generic", "M4 model \(sku.model) must never fall back to generic")
            #expect(board.ispSetfileName == "isp-setfile-\(sku.board).bin", "M4 model \(sku.model) must not fall back to j413 ISP setfile")
            #expect(board.defaultWlanBoardCodename == sku.codename, "Unexpected codename for \(sku.model)")
            #expect(board.tpmtFirmwareName == "tpmtfw-\(sku.board).bin")
        }

        // Live-silicon verified Mac16,13 (MacBook Air 15" M4 2025, J715AP, T8132) & Mac16,12 (J713AP)
        let air15M4 = HardwareInspector.resolveBoardProfile(modelIdentifier: "Mac16,13")
        #expect(air15M4.boardId == "j715")
        #expect(air15M4.screenWidth == 2880)
        #expect(air15M4.screenHeight == 1864)
        #expect(air15M4.speakerCount == 6)
        #expect(air15M4.defaultWlanBoardCodename == "kos")
        #expect(air15M4.ispSetfileName == "isp-setfile-j715.bin")
        #expect(air15M4.tpmtFirmwareName == "tpmtfw-j715.bin")

        let air13M4 = HardwareInspector.resolveBoardProfile(modelIdentifier: "Mac16,12")
        #expect(air13M4.boardId == "j713")
        #expect(air13M4.screenWidth == 2560)
        #expect(air13M4.screenHeight == 1664)
        #expect(air13M4.speakerCount == 4)

        // Compatible-token fallback when modelIdentifier is empty (live ioreg format)
        let ioregSample = """
        "compatible" = <"J715AP","Mac16,13","AppleARM">
        """
        let tokens = HardwareInspector.parseCompatibleTokens(fromIoreg: ioregSample)
        #expect(tokens.contains("J715AP"))
        #expect(tokens.contains("Mac16,13"))
        let fromCompat = HardwareInspector.resolveBoardProfile(modelIdentifier: "", compatibleTokens: tokens)
        #expect(fromCompat.boardId == "j715")
        #expect(fromCompat.speakerCount == 6)

        // Explicit Mac16,9 check even with empty CPU brand string
        let studioM4Max = HardwareInspector.mapSoCProfile(modelIdentifier: "Mac16,9", cpuBrand: "")
        #expect(studioM4Max.socId == "t6041")
        #expect(studioM4Max.marketingName == "Apple M4 Max")
        #expect(studioM4Max.bootBinName == "asiwin-t6041-boot.bin")
        #expect(studioM4Max.wifiChip == "bcm4388c2")
    }

    @Test("M2e: macOS 26+ hollow APFS stub block, zero shasum/awk/python3 in 1TR script, CryptoKit digests, and dynamic M2/M4 board IDs")
    func m2eMacOS26StubSafetyAnd1TRScriptParity() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-m2e-stub-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        // 1. Hollow stub creation MUST throw on macOS 26+ when confirmRealVolumeGroup == false
        let blockedDir = tmp.appendingPathComponent("blocked-26", isDirectory: true)
        var threwBlocked = false
        do {
            _ = try StubOSManager.materializeStubOSFiles(
                at: blockedDir,
                socId: "t6041",
                macOSVersion: "26.2",
                macOSBuild: "26C100",
                confirmRealVolumeGroup: false
            )
        } catch StubOSError.hollowStubBlockedOnMacOS26 {
            threwBlocked = true
        }
        #expect(threwBlocked, "macOS 26+ hollow stub materialization must throw when real VG is not confirmed")

        // 2. Confirmed real 2nd macOS VG on macOS 26+ succeeds, skips hollow SystemVersion.plist, and embeds CryptoKit MD5
        let bootBinURL = tmp.appendingPathComponent("asiwin-t6041-boot.bin")
        try Data("ASIBOOT0_M4_MAX_PAYLOAD".utf8).write(to: bootBinURL)
        let digests = try StubOSManager.computeBootBinDigests(at: bootBinURL)
        #expect(digests.md5.count == 32)
        #expect(digests.sha256.count == 64)

        let allowedDir = tmp.appendingPathComponent("allowed-26", isDirectory: true)
        let artifacts = try StubOSManager.materializeStubOSFiles(
            at: allowedDir,
            socId: "t6041",
            macOSVersion: "26.2",
            macOSBuild: "26C100",
            bootBinSourceURL: bootBinURL,
            confirmRealVolumeGroup: true
        )
        #expect(!fm.fileExists(atPath: artifacts.systemVersionPlistURL.path), "macOS 26+ must NEVER write hollow SystemVersion.plist")
        #expect(!fm.fileExists(atPath: artifacts.platformSupportPlistURL.path), "macOS 26+ must NEVER write hollow PlatformSupport.plist")
        #expect(fm.fileExists(atPath: artifacts.setup1TRScriptURL.path))

        let script1TR = try String(contentsOf: artifacts.setup1TRScriptURL, encoding: .utf8)
        #expect(script1TR.contains("asiwin-t6041-boot.bin"))
        #expect(script1TR.contains("md5 -q"))
        #expect(script1TR.contains(digests.md5))
        #expect(!script1TR.contains("shasum"), "1TR script must NEVER call shasum (absent in 1TR)")
        #expect(!script1TR.contains("awk"), "1TR script must NEVER call awk (absent in 1TR)")
        #expect(!script1TR.contains("python3"), "1TR script must NEVER call python3 (absent in 1TR)")

        // 3. Dynamic PlatformSupport.plist includes M2 & M4 board IDs (incl. J715AP for Mac16,13)
        let plistXML = try StubOSManager.renderPlatformSupportPlist(
            supportedModels: ["Mac14,2", "Mac16,5", "Mac16,12", "Mac16,13"],
            socId: "t8132"
        )
        #expect(plistXML.contains("J413AP"))
        #expect(plistXML.contains("J616cAP"))
        #expect(plistXML.contains("J713AP"))
        #expect(plistXML.contains("J715AP"))

        // 4. SafetyPolicy blocks LIVE install on macOS 26+ without confirmRealMacOSVolumeGroup, passes when confirmed, and skips hollow APFS stub
        let m4Hw = HardwareSnapshot(
            modelIdentifier: "Mac16,13",
            serialNumber: "M4TEST26",
            cpuBrand: "Apple M4",
            architecture: "arm64",
            ramBytes: 24 * gib,
            macOSVersion: "26.2",
            macOSBuild: "26C100",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac16,13", cpuBrand: "Apple M4"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: makeContainer(totalGiB: 500, freeGiB: 200),
            wimlibPath: nil,
            qemuImgPath: nil
        )
        var liveUnconfirmed = InstallOptions()
        liveUnconfirmed.mode = .live
        liveUnconfirmed.confirmRealMacOSVolumeGroup = false
        let unconfirmedLive = SafetyPolicy.evaluatePreflight(
            hardware: m4Hw,
            image: nil,
            plan: nil,
            assets: nil,
            options: liveUnconfirmed
        )
        let stubCheckBlocked = try #require(unconfirmedLive.first(where: { $0.id == "macos_stub_policy" }))
        #expect(stubCheckBlocked.severity == .blocker)

        var liveConfirmed = InstallOptions()
        liveConfirmed.mode = .live
        liveConfirmed.confirmRealMacOSVolumeGroup = true
        let confirmedLive = SafetyPolicy.evaluatePreflight(
            hardware: m4Hw,
            image: nil,
            plan: nil,
            assets: nil,
            options: liveConfirmed
        )
        let stubCheckPass = try #require(confirmedLive.first(where: { $0.id == "macos_stub_policy" }))
        #expect(stubCheckPass.severity == .pass)

        let plan26 = try #require(SafetyPolicy.computeAutoPartitionPlan(container: makeContainer(totalGiB: 500, freeGiB: 200), requestedWinGiB: nil, autoSelect: true))
        let cmds26 = SafetyPolicy.buildExecutionPlan(
            hardware: m4Hw,
            image: nil,
            plan: plan26,
            assets: nil,
            options: liveConfirmed
        )
        #expect(!cmds26.contains { $0.arguments.contains("APFS") && $0.arguments.contains("AsiWin") }, "macOS 26+ plan must skip hollow APFS AsiWin stub creation")
        #expect(!cmds26.contains { $0.arguments.contains("/Volumes/AsiWin/System/Library/CoreServices/SystemVersion.plist") })
    }

    @Test("M2e: AsiWin-M4-Installer / AsiWin-Installer discovery, AppleAgxWddm + Borealis UMDs, AppleMediaMft regsvr32, and single-entry Khronos Vulkan ICD")
    func m2eM4BundleWddmBorealisAndPhase2Parity() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-m2e-m4-\(UUID().uuidString)", isDirectory: true)
        let vols = tmp.appendingPathComponent("Volumes", isDirectory: true)
        let m4Bundle = vols.appendingPathComponent("Samsung SSD/AsiWin-M4-Installer", isDirectory: true)
        let appDir = tmp.appendingPathComponent("Applications/AsiWin Installer.app", isDirectory: true)
        let imagesDir = m4Bundle.appendingPathComponent("images", isDirectory: true)
        let driversDir = m4Bundle.appendingPathComponent("wdk-signed", isDirectory: true)
        let wddmDir = m4Bundle.appendingPathComponent("AppleAgxWddm", isDirectory: true)
        let umdDir = m4Bundle.appendingPathComponent("BorealisUMD", isDirectory: true)
        let fwDir = m4Bundle.appendingPathComponent("firmware-pack", isDirectory: true)

        for d in [
            appDir, imagesDir, driversDir, wddmDir, umdDir,
            fwDir.appendingPathComponent("brcm", isDirectory: true),
            fwDir.appendingPathComponent("AppleFirmware/isp", isDirectory: true),
            fwDir.appendingPathComponent("j715-vendorfw", isDirectory: true),
        ] {
            try fm.createDirectory(at: d, withIntermediateDirectories: true)
        }
        defer { try? fm.removeItem(at: tmp) }

        // Create valid ASIBOOT0 t8132 boot.bin
        var bootBytes = Data(repeating: 0, count: 0x4100)
        let hdrOff = 0x4000
        bootBytes.replaceSubrange(hdrOff..<(hdrOff + 8), with: Data("ASIBOOT0".utf8))
        bootBytes[hdrOff + 8] = 0x01
        bootBytes[hdrOff + 10] = 0xA0
        bootBytes.replaceSubrange((hdrOff + 20)..<(hdrOff + 25), with: Data("t8132".utf8))
        try bootBytes.write(to: imagesDir.appendingPathComponent("asiwin-t8132-boot.bin"))

        // Populate all 10 WDK drivers + AppleMediaMft.dll
        for name in AssetInventory.expectedSignedDriverBundles {
            let sub = driversDir.appendingPathComponent(name, isDirectory: true)
            try fm.createDirectory(at: sub, withIntermediateDirectories: true)
            try Data("sys".utf8).write(to: sub.appendingPathComponent("\(name).sys"))
            try Data("inf".utf8).write(to: sub.appendingPathComponent("\(name).inf"))
            try Data("cat".utf8).write(to: sub.appendingPathComponent("\(name.lowercased()).cat"))
            if name == "AppleMedia" {
                try Data("mft-dll".utf8).write(to: sub.appendingPathComponent("AppleMediaMft.dll"))
            }
        }

        // Populate optional AppleAgxWddm + Borealis UMDs
        try Data("wddm-sys".utf8).write(to: wddmDir.appendingPathComponent("AppleAgxWddm.sys"))
        try Data("wddm-inf".utf8).write(to: wddmDir.appendingPathComponent("AppleAgxWddm.inf"))
        for umd in AssetInventory.expectedBorealisUmdFiles {
            try Data("umd".utf8).write(to: umdDir.appendingPathComponent(umd))
        }

        // Populate M4 firmware pack (j715-vendorfw)
        try Data("wifi".utf8).write(to: fwDir.appendingPathComponent("brcm/brcmfmac4388c2-pcie.bin"))
        try Data("isp".utf8).write(to: fwDir.appendingPathComponent("AppleFirmware/isp/isp-setfile-j715.bin"))
        try Data("tpmt".utf8).write(to: fwDir.appendingPathComponent("j715-vendorfw/tpmtfw-j715.bin"))
        try Data("{\"ok\":true}".utf8).write(to: fwDir.appendingPathComponent("firmware_manifest.json"))

        let m4Hw = HardwareSnapshot(
            modelIdentifier: "Mac16,13",
            serialNumber: "M4BUNDLE",
            cpuBrand: "Apple M4",
            architecture: "arm64",
            ramBytes: 24 * gib,
            macOSVersion: "15.4",
            macOSBuild: "24E248",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac16,13", cpuBrand: "Apple M4"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: makeContainer(totalGiB: 500, freeGiB: 200),
            wimlibPath: nil,
            qemuImgPath: nil
        )

        let inv = ImageInspector.discoverAssets(
            hardware: m4Hw,
            customRepoRoot: nil,
            bundleURL: appDir,
            volumesRoot: vols,
            includeSystemFallbacks: false
        )
        #expect(inv.standaloneBundleRoot == m4Bundle.standardizedFileURL.path)
        #expect(inv.bootBinValid)
        #expect(inv.bootBinPath?.hasSuffix("asiwin-t8132-boot.bin") == true)
        #expect(inv.signedDriverCount == 10)
        #expect(inv.appleMediaMftPresent)
        #expect(inv.appleAneBundlePresent)
        #expect(inv.appleAgxWddmPresent)
        #expect(inv.borealisVulkanIcdPresent)
        #expect(inv.borealisUmdFiles.contains("AuroraD3D11Triton.dll"))
        #expect(inv.borealisUmdFiles.contains("AuroraD3D12.dll"))
        #expect(inv.borealisUmdFiles.contains("vulkan_asahi.dll"))
        #expect(inv.borealisUmdFiles.contains("dxvk_d3d11.dll"))
        #expect(inv.borealisUmdFiles.contains("asahi_d3dkmt_icd.json"))
        #expect(inv.hasAnyVulkanIcd)
        #expect(inv.firmwarePackValid)

        // Execution plan stages AppleAgxWddm and BorealisUMD safely
        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: makeContainer(totalGiB: 500, freeGiB: 200), requestedWinGiB: nil, autoSelect: true))
        let cmds = SafetyPolicy.buildExecutionPlan(hardware: m4Hw, image: nil, plan: plan, assets: inv, options: InstallOptions())
        #expect(cmds.contains { $0.arguments.contains("/Volumes/ASIWIN_TMP/AsiWinStaging/AppleAgxWddm") })
        #expect(cmds.contains { $0.arguments.contains("/Volumes/ASIWIN_TMP/AsiWinStaging/BorealisUMD") })
        for cmd in cmds {
            #expect(SafetyPolicy.validateCommandSafety(cmd), "M4 command failed SafetyPolicy: \(cmd.renderedCommandLine)")
        }

        // Phase-2 WinPE script + Unattend.xml: AppleMediaMft.dll regsvr32, WDDM, Borealis UMDs, single-entry Khronos Vulkan ICD
        let manifest = Phase2DeployGenerator.makeDeployManifest(hardware: m4Hw, image: nil, options: InstallOptions())
        #expect(manifest.bootBinName == "asiwin-t8132-boot.bin")
        let deployJSON = try Phase2DeployGenerator.renderDeployManifestJSON(manifest)
        #expect(deployJSON.contains("asiwin-t8132-boot.bin"))
        let ps1 = Phase2DeployGenerator.renderPhase2WinPEDeployScript(manifest: manifest)
        #expect(ps1.contains("AppleMediaMft.dll"))
        #expect(ps1.contains("AppleAgxWddm"))
        #expect(ps1.contains("AuroraD3D11Triton.dll"))
        #expect(ps1.contains("asahi_d3dkmt_icd.json"))
        #expect(ps1.contains("Remove-ItemProperty -Path $vkDriversReg -Name $staleIcd"))
        #expect(ps1.contains("$cfg.bootBinName"))

        let unattend = Phase2DeployGenerator.renderUnattendXml(manifest: manifest)
        #expect(unattend.contains("regsvr32.exe /s C:\\AsiWin\\AppleMediaMft.dll"))
    }

    @Test func winPEStartnetLaunchesLiveVLinkAgentCleanly() throws {
        let startnet = Phase2DeployGenerator.renderWinPEStartnetCmd()
        let wpeinitRange = try #require(startnet.range(of: "wpeinit"))
        let guardRange = try #require(startnet.range(of: "if exist \"X:\\AsiWin\\AsiWinAgent.exe\""))
        let launchRange = try #require(startnet.range(of: "start \"\" /B X:\\AsiWin\\AsiWinAgent.exe --console"))
        let deployRange = try #require(startnet.range(of: "ASIWIN_DEPLOY.json"))

        // Order: wpeinit -> optional X:\AsiWin\AsiWinAgent.exe launch -> ASIWIN_DEPLOY.json discovery
        #expect(wpeinitRange.upperBound < guardRange.lowerBound)
        #expect(guardRange.upperBound < launchRange.lowerBound)
        #expect(launchRange.upperBound < deployRange.lowerBound)

        // Backward compatibility when AsiWinAgent.exe is absent: no error/else inside the agent guard block
        let agentBlock = String(startnet[guardRange.lowerBound..<deployRange.lowerBound])
        #expect(!agentBlock.contains("ERROR"))
        #expect(!agentBlock.contains("else"))
        #expect(startnet.contains("PS_EXE"))
        #expect(startnet.contains("asiwin_phase2_deploy.ps1"))
    }

    @Test("startnet.cmd checks PowerShell availability and falls back cleanly to pure-WinPE asiwin_phase2_deploy.cmd when powershell.exe is absent")
    func winPEStartnetFallsBackToPureCmdWhenPowerShellAbsent() throws {
        let startnet = Phase2DeployGenerator.renderWinPEStartnetCmd()

        // Pure ASCII + CRLF line endings for WinPE cmd.exe
        #expect(startnet.utf8.allSatisfy { $0 < 0x80 })
        #expect(startnet.contains("\r\n"))

        // Checks fixed PS_EXE path directly (ZERO `where.exe` dependency in minimal WinPE!)
        #expect(startnet.contains("if exist \"%PS_EXE%\" set \"HAS_PS=1\""))
        #expect(!startnet.contains("where powershell.exe"))
        #expect(startnet.contains("set \"HAS_PS=0\""))
        #expect(startnet.contains("if \"!HAS_PS!\"==\"1\""))

        // Preserves PowerShell deployer when powershell.exe + .ps1 are both present
        #expect(startnet.contains("if exist \"%%D:\\AsiWinStaging\\asiwin_phase2_deploy.ps1\""))
        #expect(startnet.contains("if exist \"%%D:\\asiwin_phase2_deploy.ps1\""))
        #expect(startnet.contains("\"!PS_EXE!\" -NoProfile -ExecutionPolicy Bypass -File \"%%D:\\AsiWinStaging\\asiwin_phase2_deploy.ps1\""))

        // Falls back cleanly to pure-WinPE asiwin_phase2_deploy.cmd when powershell.exe is absent
        let psRange = try #require(startnet.range(of: "asiwin_phase2_deploy.ps1"))
        let cmdStageRange = try #require(startnet.range(of: "call \"%%D:\\AsiWinStaging\\asiwin_phase2_deploy.cmd\""))
        let cmdRootRange = try #require(startnet.range(of: "call \"%%D:\\asiwin_phase2_deploy.cmd\""))
        #expect(psRange.upperBound < cmdStageRange.lowerBound)
        #expect(cmdStageRange.upperBound < cmdRootRange.lowerBound)

        // Must NOT hard-fail solely because WinPE-PowerShell is absent
        #expect(!startnet.contains("WinPE-PowerShell component missing"))
    }

    @Test("Pure-WinPE asiwin_phase2_deploy.cmd has zero powershell/findstr calls, enforces macOS/APFS/ISC/Recovery safety, bakes manifest values, and runs all DISM/bcdboot/chkdsk steps")
    func pureWinPEPhase2DeployCmdSafetyAndCompleteness() throws {
        let win11Guid = "11111111-2222-3333-4444-555555555511"
        let winEspGuid = "EEEEEEEE-2222-3333-4444-5555555555E5"
        let tmpGuid = "AAAAAAAA-2222-3333-4444-5555555555AA"
        let stubGuid = "A51A5100-2222-3333-4444-5555555555A5"

        var opts = InstallOptions()
        opts.selectedWimIndex = 6
        let m4Hw = HardwareSnapshot(
            modelIdentifier: "Mac16,13",
            serialNumber: "M4WINPE01",
            cpuBrand: "Apple M4",
            architecture: "arm64",
            ramBytes: 24 * gib,
            macOSVersion: "15.4",
            macOSBuild: "24E248",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac16,13", cpuBrand: "Apple M4"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: makeContainer(totalGiB: 500, freeGiB: 200),
            wimlibPath: nil,
            qemuImgPath: nil
        )
        let manifest = Phase2DeployGenerator.makeDeployManifest(
            hardware: m4Hw,
            image: WindowsImageInfo(
                path: "/tmp/Win11_25H2_ARM64.iso",
                fileName: "Win11_25H2_ARM64.iso",
                kind: .iso,
                fileSizeBytes: 6_500 * mib,
                isARM64Verified: true,
                magicSummary: "UDF ISO"
            ),
            options: opts,
            win11PartitionGuid: win11Guid,
            winEspPartitionGuid: winEspGuid,
            asiWinTmpPartitionGuid: tmpGuid,
            asiWinStubPartitionGuid: stubGuid
        )

        let cmd = Phase2DeployGenerator.renderPhase2WinPEDeployCmd(manifest: manifest)
        let lower = cmd.lowercased()

        // 1. Pure ASCII + CRLF + ZERO forbidden non-WinPE commands (no powershell, pwsh, findstr, tee, where)
        #expect(cmd.utf8.allSatisfy { $0 < 0x80 })
        #expect(cmd.contains("\r\n"))
        #expect(!lower.contains("powershell.exe"))
        #expect(!lower.contains("powershell"))
        #expect(!lower.contains("pwsh"))
        #expect(!lower.contains("findstr"))
        #expect(!lower.contains("tee "))

        // 2. Baked-in manifest constants (zero JSON parsing required in WinPE)
        #expect(cmd.contains("set \"EXPECTED_WIN11_GUID=\(win11Guid)\""))
        #expect(cmd.contains("set \"EXPECTED_WINESP_GUID=\(winEspGuid)\""))
        #expect(cmd.contains("set \"EXPECTED_TMP_GUID=\(tmpGuid)\""))
        #expect(cmd.contains("set \"EXPECTED_STUB_GUID=\(stubGuid)\""))
        #expect(cmd.contains("set \"BOARD_MODEL=Mac16,13\""))
        #expect(cmd.contains("set \"BOARD_ID=j715\""))
        #expect(cmd.contains("set \"EDITION_INDEX=6\""))
        #expect(cmd.contains("set \"IMAGE_REL_PATH=AsiWinStaging\\sources\\install.wim\""))
        #expect(cmd.contains("set \"BOOT_BIN_NAME=asiwin-t8132-boot.bin\""))

        // 3. Strict macOS / APFS / iSCPreboot / Recovery / HFS+ / CoreStorage partition protection
        #expect(cmd.contains("7C3457EF-0000-11AA-AA11-00306543ECAC")) // Apple APFS
        #expect(cmd.contains("69646961-6700-11AA-AA11-00306543ECAC")) // Apple APFS ISC / iSCPreboot
        #expect(cmd.contains("52637672-7900-11AA-AA11-00306543ECAC")) // Apple APFS Recovery
        #expect(cmd.contains("426F6F74-0000-11AA-AA11-00306543ECAC")) // Apple_Boot
        #expect(cmd.contains("48465300-0000-11AA-AA11-00306543ECAC")) // Apple HFS+
        #expect(cmd.contains("53746F72-6167-11AA-AA11-00306543ECAC")) // Apple CoreStorage
        #expect(cmd.contains("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")) // Microsoft Basic Data allowlist for WIN11
        #expect(cmd.contains("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")) // EFI System Partition for WINESP
        #expect(cmd.contains("ASIWIN_TMP"))
        #expect(cmd.contains("Macintosh"))
        #expect(cmd.contains("Recovery"))
        #expect(cmd.contains("Preboot"))
        #expect(cmd.contains("if not \"%WIN11_MATCHES%\"==\"1\""))
        #expect(cmd.contains("if not \"%WINESP_MATCHES%\"==\"1\""))

        // 4. Native 4Kn NTFS format, DISM apply & driver inject, firmware, Unattend.xml, SetupComplete.cmd,
        //    single-entry Vulkan ICD, 4-entry UEFI BCD, chkdsk + dirty query, completion marker & reboot
        #expect(cmd.contains("diskpart.exe /s"))
        #expect(cmd.contains("format fs=ntfs quick unit=4096 label=\"WIN11\""))
        #expect(cmd.contains("assign letter=W"))
        #expect(cmd.contains("assign letter=S"))
        #expect(cmd.contains("dism.exe /Apply-Image /ImageFile:\"%IMAGE_PATH%\" /Index:%EDITION_INDEX% /ApplyDir:W:\\"))
        #expect(cmd.contains("dism.exe /Image:W:\\ /Add-Driver /Driver:\"%DRIVERS_DIR%\" /Recurse /ForceUnsigned"))
        #expect(cmd.contains("W:\\Windows\\System32\\drivers\\brcm"))
        #expect(cmd.contains("W:\\Windows\\System32\\drivers\\AppleWlanBt\\firmware\\brcm"))
        #expect(cmd.contains("W:\\Windows\\System32\\drivers\\AppleFirmware"))
        #expect(cmd.contains("W:\\Windows\\Panther\\Unattend.xml"))
        #expect(cmd.contains("W:\\Windows\\Setup\\Scripts\\SetupComplete.cmd"))
        #expect(cmd.contains("reg.exe load HKLM\\ASIWIN_OFFLINE_VK"))
        #expect(cmd.contains("bcdboot.exe W:\\Windows /s S: /f UEFI"))
        #expect(cmd.contains("bcdedit.exe /store \"%BCD_STORE%\" /set {default} hypervisorlaunchtype off"))
        #expect(cmd.contains("bcdedit.exe /store \"%BCD_STORE%\" /set {default} testsigning on"))
        #expect(cmd.contains("bcdedit.exe /store \"%BCD_STORE%\" /set {default} nointegritychecks on"))
        #expect(cmd.contains("S:\\m1n1\\boot.bin"))
        #expect(cmd.contains("AsiWin Rescue WinPE"))
        #expect(cmd.contains("chkdsk.exe W: /f /x"))
        #expect(cmd.contains("chkdsk.exe W: > \"X:\\asiwin_chkdsk_verify.txt\""))
        #expect(cmd.contains("fsutil.exe dirty query W:"))
        #expect(!cmd.contains("NOT Dirty")) // 100% locale-independent (never parses English "NOT Dirty")
        #expect(cmd.contains("ASIWIN_PHASE2_COMPLETE.json"))
        #expect(cmd.contains("S:\\EFI\\ASIWIN\\phase2_complete.flag"))
        #expect(cmd.contains("wpeutil.exe reboot"))

        // 5. Staging & live GPT GUID patching integration
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-phase2-cmd-\(UUID().uuidString)", isDirectory: true)
        let fakeHome = tmp.appendingPathComponent("home", isDirectory: true)
        let fakeMeta = tmp.appendingPathComponent("meta", isDirectory: true)
        try fm.createDirectory(at: fakeHome, withIntermediateDirectories: true)
        try fm.createDirectory(at: fakeMeta, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: makeContainer(totalGiB: 500, freeGiB: 200), requestedWinGiB: nil, autoSelect: true))
        let artifacts = try StagingReclaimManager.installSupportArtifacts(
            hardware: m4Hw,
            plan: plan,
            options: opts,
            homeDirectory: fakeHome,
            stagingMetaDirectory: fakeMeta
        )
        #expect(fm.fileExists(atPath: artifacts.phase2DeployCmdScriptURL.path))
        let stagedCmd = try String(contentsOf: artifacts.phase2DeployCmdScriptURL, encoding: .utf8)
        #expect(!stagedCmd.lowercased().contains("powershell"))
        #expect(!stagedCmd.lowercased().contains("findstr"))
        #expect(stagedCmd.contains(Phase2DeployGenerator.placeholderWin11Guid))

        let cmds = SafetyPolicy.buildExecutionPlan(hardware: m4Hw, image: nil, plan: plan, assets: nil, options: opts)
        #expect(cmds.contains { $0.stage == .injectDrivers && $0.arguments.contains("/Volumes/ASIWIN_TMP/AsiWinStaging/asiwin_phase2_deploy.cmd") })
        #expect(cmds.contains { $0.stage == .injectDrivers && $0.arguments.contains("/Volumes/ASIWIN_TMP/asiwin_phase2_deploy.cmd") })
        for planned in cmds {
            #expect(SafetyPolicy.validateCommandSafety(planned), "Planned command failed SafetyPolicy: \(planned.renderedCommandLine)")
        }

        let privScript = InstallPipeline.renderPrivilegedScript(
            plannedCommands: cmds,
            options: opts,
            physicalDisk: "disk0",
            apfsPhysicalStore: "disk0s2",
            stagingMetaDirectory: fakeMeta.path
        )
        #expect(privScript.contains("asiwin_phase2_deploy.cmd"))

        // 6. Verify strict WinPE batch static linter (tools/lint_winpe_cmd.py) passes with 0 issues when available
        let repoRootURL = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent() // AsiWinInstallerCoreTests
            .deletingLastPathComponent() // Tests
            .deletingLastPathComponent() // installer
            .deletingLastPathComponent() // repo root
        let repoLinter = repoRootURL.appendingPathComponent("tools/lint_winpe_cmd.py").path
        if fm.fileExists(atPath: repoLinter) {
            let lintRes = HardwareInspector.runReadOnlyCommand(
                "/usr/bin/python3",
                arguments: [repoLinter, artifacts.phase2DeployCmdScriptURL.path]
            )
            #expect(lintRes.exitCode == 0, "lint_winpe_cmd.py failed: \(lintRes.stdout)\n\(lintRes.stderr)")
        }
    }

    // MARK: - 25. Upfront Boot Security / Performance Profiles & Unified EL2 WIN_FLAGS

    @Test("BootSecurityProfile exposes canonical M4 masks, BCD rules (Tier-B vs WHQL), and unified InstallOptions flags")
    func bootSecurityProfileCanonicalMasksAndBCDRules() {
        let gaming = BootSecurityProfile.gamingPerformance
        let nv2 = BootSecurityProfile.securityDevNV2

        #expect(gaming.rawValue == "gaming_wx")
        #expect(nv2.rawValue == "security_nv2")
        #expect(gaming.canonicalM4WinFlags == 0x0000_0007_93cf_13bf)
        #expect(gaming.canonicalM4WinFlagsHex == "0x0000000793cf13bf")
        #expect(nv2.canonicalM4WinFlags == 0x0000_0007_f3cf_13bf)
        #expect(nv2.canonicalM4WinFlagsHex == "0x00000007f3cf13bf")

        // NV2 adds ONLY bits 29 (HV_WIN_FLAG_NV2_NESTED) and 30 (HV_WIN_FLAG_NV2_VBS)
        #expect((nv2.canonicalM4WinFlags ^ gaming.canonicalM4WinFlags) == ((1 << 29) | (1 << 30)))

        // BCD rules: Gaming always off/off; NV2 hypervisor=auto, VSM=off on Tier-B test-signed (prevents 0x7B BSOD on AppleAns.sys!) and auto iff WHQL-signed
        #expect(gaming.bcdHypervisorLaunchType == "off")
        #expect(gaming.bcdVsmLaunchType(whqlSigned: false) == "off")
        #expect(gaming.bcdVsmLaunchType(whqlSigned: true) == "off")
        #expect(nv2.bcdHypervisorLaunchType == "auto")
        #expect(nv2.bcdVsmLaunchType(whqlSigned: false) == "off")
        #expect(nv2.bcdVsmLaunchType(whqlSigned: true) == "auto")

        // Unified InstallOptions: resolvedWinFlagsHex == computedEl2FlagsHex == standaloneWinFlagsHex
        var opts = InstallOptions()
        #expect(opts.bootProfile == .gamingPerformance)
        #expect(opts.resolvedWinFlags64 == 0x0000_0007_93cf_13bf)
        #expect(opts.resolvedWinFlagsHex == "0x0000000793cf13bf")
        #expect(opts.computedEl2FlagsHex == opts.resolvedWinFlagsHex)
        #expect(opts.standaloneWinFlagsHex == opts.resolvedWinFlagsHex)

        opts.bootProfile = .securityDevNV2
        #expect(opts.resolvedWinFlags64 == 0x0000_0007_f3cf_13bf)
        #expect(opts.resolvedWinFlagsHex == "0x00000007f3cf13bf")
        #expect(opts.computedEl2FlagsHex == opts.resolvedWinFlagsHex)
        #expect(opts.standaloneWinFlagsHex == opts.resolvedWinFlagsHex)
    }

    // MARK: - 26. WindowsAccountValidator Strict Validation & UTF-16LE Base64 Password Encoding

    @Test("WindowsAccountValidator strictly validates ASCII usernames and rejects all Windows reserved and DOS device names")
    func windowsAccountValidatorUsernameRules() {
        for valid in ["User", "nikita", "Dev.User_01-a", "A", "ABCDEFGHIJ1234567890"] {
            #expect(WindowsAccountValidator.validateUsername(valid).isEmpty, "Expected valid username: \(valid)")
        }

        let invalidNames = [
            "",
            "   ",
            "1user",
            ".leadingdot",
            "trailing.",
            "has space",
            "Никита",
            "waytoolongusername123",
            "user@domain",
            "Administrator",
            "administrator",
            "Admin",
            "Guest",
            "DefaultAccount",
            "WDAGUtilityAccount",
            "SYSTEM",
            "CON",
            "con",
            "PRN",
            "AUX",
            "NUL",
            "COM1",
            "COM9",
            "LPT1",
            "LPT9",
            "CON.dev",
            "NUL.1",
            "Public",
            "Default",
            "All Users"
        ]
        for bad in invalidNames {
            let errs = WindowsAccountValidator.validateUsername(bad)
            #expect(!errs.isEmpty, "Expected invalid username to be rejected: '\(bad)'")
            #expect(errs.allSatisfy { $0.field == .username })
        }
    }

    @Test("WindowsAccountValidator enforces NetBIOS computerName rules and rejects case-insensitive username==computerName collision")
    func windowsAccountValidatorComputerNameAndCollision() {
        for valid in ["ASIWIN-MAC", "ASIWIN-J613", "M4-DEV1", "A"] {
            #expect(WindowsAccountValidator.validateComputerName(valid).isEmpty, "Expected valid computerName: \(valid)")
        }

        let invalidHosts = ["", "-LEADING", "TRAILING-", "123456", "TOO-LONG-NETBIOS-16", "BAD_UNDERSCORE", "BAD SPACE", "МАК-М4"]
        for bad in invalidHosts {
            let errs = WindowsAccountValidator.validateComputerName(bad)
            #expect(!errs.isEmpty, "Expected invalid computerName to be rejected: '\(bad)'")
        }

        var colliding = WindowsSetupConfig(username: "Nikita", computerName: "NIKITA")
        let colErrs = WindowsAccountValidator.validate(colliding)
        #expect(colErrs.contains { $0.code == "matches_computer_name" })

        colliding.computerName = "ASIWIN-M4"
        #expect(WindowsAccountValidator.validate(colliding).isEmpty)
    }

    @Test("WindowsAccountValidator checks password confirmation, encodes UTF-16LE Base64 with Password suffix, and validates KLIDs")
    func windowsAccountValidatorPasswordEncodingAndKLIDs() throws {
        var cfg = WindowsSetupConfig(
            username: "Nikita",
            computerName: "ASIWIN-M4",
            password: RedactedSecret("MyP@ss123"),
            passwordConfirmation: RedactedSecret("Different")
        )
        let mismatchErrs = WindowsAccountValidator.validate(cfg)
        #expect(mismatchErrs.contains { $0.field == .passwordConfirmation })

        cfg.passwordConfirmation = RedactedSecret("MyP@ss123")
        #expect(WindowsAccountValidator.validate(cfg).isEmpty)

        // Verify UTF-16LE Base64 encoding includes exact Microsoft "Password" suffix and ZERO BOM!
        let b64 = WindowsAccountValidator.encodeUnattendPasswordBase64(cfg.password)
        let decodedData = try #require(Data(base64Encoded: b64))
        // Must NOT begin with UTF-16LE BOM (FF FE)
        #expect(!(decodedData.count >= 2 && decodedData[0] == 0xFF && decodedData[1] == 0xFE))
        let decodedString = String(data: decodedData, encoding: .utf16LittleEndian)
        #expect(decodedString == "MyP@ss123Password")
        #expect(WindowsAccountValidator.encodeUnattendPasswordBase64(.empty).isEmpty)

        // KLID validation
        #expect(WindowsAccountValidator.validateKeyboardLayouts([.usEnglish, .russian]).isEmpty)
        #expect(!WindowsAccountValidator.validateKeyboardLayouts([]).isEmpty)
        #expect(!WindowsAccountValidator.validateKeyboardLayouts([WindowsKeyboardLayout(klid: "INVALID", displayName: "Bad", shortCode: "BD")]).isEmpty)
    }

    // MARK: - 27. Strict Zero-Password-Leakage Across All Artifacts, Telemetry & Trace Bundles

    @Test("Plaintext Windows password NEVER leaks into ASIWIN_DEPLOY.json, ASIWIN_INSTALL_STATE.json, boot.cfg, /status, NDJSON, or TraceBundle")
    func passwordZeroLeakageAcrossAllArtifactsAndTelemetry() async throws {
        let secretPwd = "UltraS3cret!AsiWin#2026"
        let wrapped = RedactedSecret(secretPwd)
        #expect(wrapped.description == "[REDACTED]")
        #expect(wrapped.debugDescription == "[REDACTED]")
        #expect(!wrapped.description.contains(secretPwd))
        #expect(RedactedSecret.empty.description == "[EMPTY]")

        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-pwd-redact-\(UUID().uuidString)", isDirectory: true)
        let fakeHome = tmp.appendingPathComponent("home", isDirectory: true)
        let fakeMeta = tmp.appendingPathComponent("meta", isDirectory: true)
        let traceDir = tmp.appendingPathComponent("trace", isDirectory: true)
        let bridgeLogs = tmp.appendingPathComponent("bridge", isDirectory: true)
        try fm.createDirectory(at: fakeHome, withIntermediateDirectories: true)
        try fm.createDirectory(at: fakeMeta, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        let setupCfg = WindowsSetupConfig(
            username: "Nikita",
            displayName: "Никита",
            computerName: "ASIWIN-M4",
            password: RedactedSecret(secretPwd),
            passwordConfirmation: RedactedSecret(secretPwd),
            locale: "ru-RU",
            detectedWimUILanguage: "ru-RU",
            keyboardLayouts: [.usEnglish, .russian],
            timezone: "Europe/Moscow",
            bitLockerPolicy: .disabledPreventAutoEncrypt
        )
        var opts = InstallOptions()
        opts.windowsSetupConfig = setupCfg

        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: makeContainer(totalGiB: 500, freeGiB: 200), requestedWinGiB: nil, autoSelect: true))
        let artifacts = try StagingReclaimManager.installSupportArtifacts(
            hardware: nil,
            plan: plan,
            options: opts,
            homeDirectory: fakeHome,
            stagingMetaDirectory: fakeMeta
        )

        // Check every non-Unattend staged artifact contains ZERO occurrences of secretPwd or "password" JSON key
        for url in [
            artifacts.deployManifestURL,
            artifacts.stateJSONURL,
            artifacts.bootCfgURL,
            artifacts.bootSlotsURL,
            artifacts.healthServiceScriptURL,
            artifacts.phase2DeployScriptURL,
            artifacts.phase2DeployCmdScriptURL,
            artifacts.reclaimScriptURL
        ] {
            let content = try String(contentsOf: url, encoding: .utf8)
            #expect(!content.contains(secretPwd), "Password leaked into \(url.lastPathComponent)!")
        }
        let deployJSON = try String(contentsOf: artifacts.deployManifestURL, encoding: .utf8)
        #expect(!deployJSON.lowercased().contains("\"password\""))

        // Unattend.xml MUST contain ONLY UTF-16LE Base64 with <PlainText>false</PlainText>, NEVER raw plaintext!
        let unattend = try String(contentsOf: artifacts.unattendXmlURL, encoding: .utf8)
        let expectedB64 = WindowsAccountValidator.encodeUnattendPasswordBase64(wrapped)
        #expect(!unattend.contains(secretPwd))
        #expect(unattend.contains("<Value>\(expectedB64)</Value>"))
        #expect(unattend.contains("<PlainText>false</PlainText>"))

        // Check InstallerController + TraceBundleSnapshot JSON/LOG + DevTelemetryBridge /status & NDJSON
        let controller = await MainActor.run {
            InstallerController(autoStartTelemetryBridge: false)
        }
        let bridge = DevTelemetryBridge(controller: controller, preferredPort: 0, enableBonjour: false, logsDirectory: bridgeLogs, token: "redact-tok")
        await MainActor.run {
            controller.attachTelemetryBridge(bridge)
            controller.updateWindowsSetupConfig(setupCfg)
            controller.setWindowsPassword(secretPwd, confirmation: secretPwd)
        }
        bridge.start()
        defer { bridge.stop() }
        for _ in 0..<40 where bridge.boundPort == nil {
            try await Task.sleep(nanoseconds: 25_000_000)
        }
        let port = try #require(bridge.boundPort)

        let sessionCfg = URLSessionConfiguration.ephemeral
        sessionCfg.timeoutIntervalForRequest = 5
        let session = URLSession(configuration: sessionCfg)
        let (statusData, _) = try await session.data(from: URL(string: "http://127.0.0.1:\(port)/status")!)
        let statusRaw = String(decoding: statusData, as: UTF8.self)
        #expect(!statusRaw.contains(secretPwd))
        #expect(!statusRaw.contains("\"password\""))

        let exportedJSONURL = try await MainActor.run {
            try #require(controller.exportTraceBundle(to: traceDir))
        }
        let exportedLogURL = exportedJSONURL.deletingPathExtension().appendingPathExtension("log")
        let exportedJSON = try String(contentsOf: exportedJSONURL, encoding: .utf8)
        let exportedLog = try String(contentsOf: exportedLogURL, encoding: .utf8)
        #expect(!exportedJSON.contains(secretPwd))
        #expect(!exportedLog.contains(secretPwd))

        bridge.flushNDJSON()
        if fm.fileExists(atPath: bridge.ndjsonFileURL.path) {
            let ndjson = try String(contentsOf: bridge.ndjsonFileURL, encoding: .utf8)
            #expect(!ndjson.contains(secretPwd))
        }
    }

    // MARK: - 28. BootConfigGenerator (boot.cfg, boot_slots.json, 4096B ASIVAULT Header + CRC32)

    @Test("BootConfigGenerator renders boot.cfg, A/B boot_slots.json with SHA-256, and CRC32-verified 4096-byte ASIVAULT header")
    func bootConfigGeneratorBootCfgSlotsAndVaultHeader() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-bootcfg-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        let fakeBootBin = tmp.appendingPathComponent("asiwin-t8132-boot.bin")
        try Data(repeating: 0xAB, count: 4096).write(to: fakeBootBin)

        // Profile A: Gaming Thin-EL2 W^X
        let specA = BootConfigSpec(
            profile: .gamingPerformance,
            winFlagsHex: BootSecurityProfile.gamingPerformance.canonicalM4WinFlagsHex,
            vaultGuid: "12345678-1111-2222-3333-444444444444",
            socId: "t8132",
            boardId: "j613",
            bootBinName: "asiwin-t8132-boot.bin",
            whqlSigned: false
        )
        let cfgA = BootConfigGenerator.renderBootCfg(specA)
        let parsedA = BootConfigGenerator.parseBootCfg(cfgA)
        #expect(parsedA["profile"] == "gaming_wx")
        #expect(parsedA["el2_wx"] == "1")
        #expect(parsedA["feat_nv2"] == "0")
        #expect(parsedA["win_flags"] == "0x0000000793cf13bf")
        #expect(parsedA["vault_guid"] == "12345678-1111-2222-3333-444444444444")
        #expect(parsedA["active_slot"] == "A")
        #expect(parsedA["max_attempts"] == "3")
        #expect(parsedA["soc_id"] == "t8132")
        #expect(parsedA["board_id"] == "j613")
        #expect(parsedA["silent_boot"] == "1")

        // Profile B: Security & Dev NV2
        let specB = BootConfigSpec(
            profile: .securityDevNV2,
            winFlagsHex: BootSecurityProfile.securityDevNV2.canonicalM4WinFlagsHex,
            vaultGuid: "12345678-1111-2222-3333-444444444444",
            socId: "t8132",
            boardId: "j613",
            whqlSigned: true
        )
        let parsedB = BootConfigGenerator.parseBootCfg(BootConfigGenerator.renderBootCfg(specB))
        #expect(parsedB["profile"] == "security_nv2")
        #expect(parsedB["el2_wx"] == "1")
        #expect(parsedB["feat_nv2"] == "1")
        #expect(parsedB["win_flags"] == "0x00000007f3cf13bf")
        #expect(parsedB["whql_signed"] == "1")

        // A/B boot_slots.json
        let manifest = BootConfigGenerator.makeBootSlotsManifest(profile: .securityDevNV2, bootBinSourceURL: fakeBootBin)
        let json = try BootConfigGenerator.renderBootSlotsJSON(manifest)
        let decoded = try BootConfigGenerator.decodeBootSlotsJSON(Data(json.utf8))
        #expect(decoded.activeSlot == "A")
        #expect(decoded.slotA.state == "trial")
        #expect(decoded.slotA.confirmedGood == false)
        #expect(decoded.slotB.state == "confirmed")
        #expect(decoded.slotB.confirmedGood == true)
        #expect(decoded.bootAttempts == 0)
        #expect(decoded.maxAttempts == 3)
        #expect(decoded.slotA.sha256.count == 64)
        #expect(decoded.slotA.sha256 == decoded.slotB.sha256)

        // 4096-byte ASIVAULT v1 header + IEEE CRC32 integrity + tamper detection
        let vaultHdr = BootConfigGenerator.renderInitialVaultHeader(socId: "t8132", boardId: "j613")
        #expect(vaultHdr.count == 4096)
        #expect(String(decoding: vaultHdr[0..<8], as: UTF8.self) == "ASIVAULT")
        #expect(BootConfigGenerator.verifyVaultHeader(vaultHdr))

        // Flip 1 bit inside header payload -> verifyVaultHeader MUST fail!
        var tampered = vaultHdr
        tampered[20] ^= 0x01
        #expect(!BootConfigGenerator.verifyVaultHeader(tampered))
    }

    // MARK: - 29. ASIWIN_EL2_VAULT Hard Protection Across ALL Safety Gates

    @Test("ASIWIN_EL2_VAULT is hard-protected across SafetyPolicy, HardwareInspector residue, StagingReclaimManager, and Phase-2 scripts")
    func el2VaultHardProtectionAcrossAllSafetyGates() throws {
        // 1. SafetyPolicy blocks erasing ASIWIN_EL2_VAULT by label or GPT Type GUID
        let eraseByLabel = PlannedCommand(
            stage: .partition,
            description: "bad vault erase",
            executable: "/usr/sbin/diskutil",
            arguments: ["eraseVolume", "free", "none", "ASIWIN_EL2_VAULT"],
            requiresRoot: true,
            destructive: true
        )
        let eraseByGuid = PlannedCommand(
            stage: .partition,
            description: "bad vault guid erase",
            executable: "/usr/sbin/diskutil",
            arguments: ["eraseVolume", "free", "none", "%\(PartitionPlan.el2VaultGptTypeGuid)%"],
            requiresRoot: true,
            destructive: true
        )
        #expect(!SafetyPolicy.validateCommandSafety(eraseByLabel))
        #expect(!SafetyPolicy.validateCommandSafety(eraseByGuid))

        // 2. HardwareInspector MUST NEVER treat ASIWIN_EL2_VAULT as leftover install residue!
        let apfsPlist: [String: Any] = [
            "Containers": [[
                "ContainerReference": "disk3",
                "CapacityCeiling": NSNumber(value: 180 * gib),
                "CapacityFree": NSNumber(value: 40 * gib),
                "DesignatedPhysicalStore": "disk0s2",
                "Volumes": [
                    ["Name": "Macintosh HD", "Roles": ["System"]],
                    ["Name": "Data", "Roles": ["Data"]]
                ]
            ]]
        ]
        let diskListPlist: [String: Any] = [
            "AllDisksAndPartitions": [[
                "DeviceIdentifier": "disk0",
                "Size": NSNumber(value: 251 * gib),
                "Partitions": [
                    ["DeviceIdentifier": "disk0s1", "VolumeName": "iSCPreboot", "Content": "Apple_APFS_ISC", "Size": NSNumber(value: 524 * mib)],
                    ["DeviceIdentifier": "disk0s2", "VolumeName": "Macintosh HD", "Content": "Apple_APFS", "Size": NSNumber(value: 180 * gib)],
                    ["DeviceIdentifier": "disk0s4", "VolumeName": "WINESP", "Content": "EFI", "Size": NSNumber(value: 512 * mib)],
                    ["DeviceIdentifier": "disk0s5", "VolumeName": "ASIWIN_EL2_VAULT", "Content": PartitionPlan.el2VaultGptTypeGuid, "Size": NSNumber(value: 64 * mib)],
                    ["DeviceIdentifier": "disk0s6", "VolumeName": "WIN11", "Content": "Microsoft Basic Data", "Size": NSNumber(value: 55 * gib)],
                    ["DeviceIdentifier": "disk0s3", "VolumeName": "Recovery", "Content": "Apple_APFS_Recovery", "Size": NSNumber(value: 5 * gib)]
                ]
            ]]
        ]
        let apfsData = try PropertyListSerialization.data(fromPropertyList: apfsPlist, format: .xml, options: 0)
        let listData = try PropertyListSerialization.data(fromPropertyList: diskListPlist, format: .xml, options: 0)
        let containers = HardwareInspector.parseAllEligibleAPFSContainers(apfsPlistData: apfsData, diskListPlistData: listData)
        let residue = try #require(containers.first?.residue)
        #expect(!residue.slices.contains { $0.deviceIdentifier == "disk0s5" || $0.volumeName == "ASIWIN_EL2_VAULT" })

        // 3. StagingReclaimManager refuses ASIWIN_EL2_VAULT as reclaim target
        let badVaultTarget = StagingPartitionInfo(
            deviceIdentifier: "disk0s5",
            physicalDisk: "disk0",
            volumeName: "ASIWIN_EL2_VAULT",
            mountPoint: nil,
            sizeBytes: 64 * mib,
            apfsPhysicalStore: "disk0s2",
            partitionGuid: "11111111-1111-1111-1111-111111111111",
            installStatePresent: true,
            completionMarkerPresent: true
        )
        let reclaimVerdict = StagingReclaimManager.verifySafeReclaimTarget(staging: badVaultTarget)
        #expect(!reclaimVerdict.isSafeToReclaim)
    }

    // MARK: - 30. Dynamic Staging (10–12 GiB), Dynamic macOS 26+ 6 GiB Stub & RecoveryApp Without /Volumes/AsiWin Crash

    @Test("Dynamic staging reaches 12 GiB with Borealis UMDs, macOS 26+ uses 6 GiB stub sizing and stages RecoveryApp on WINESP without touching /Volumes/AsiWin")
    func dynamicStagingAndMacOS26StubSizingAndRecoveryApp() throws {
        let bigIso = WindowsImageInfo(
            path: "/tmp/Win11_25H2_ARM64.iso",
            fileName: "Win11_25H2_ARM64.iso",
            kind: .iso,
            fileSizeBytes: 7 * gib,
            isARM64Verified: true,
            magicSummary: "UDF ISO"
        )
        let borealisAssets = AssetInventory(
            repoRoot: "/tmp/repo",
            bootBinPath: "/tmp/asiwin-t8132-boot.bin",
            bootBinValid: true,
            bootBinSummary: "ASIBOOT0 OK",
            signedDriversDir: "/tmp/wdk-signed",
            signedDriverCount: 10,
            signedDriverNames: AssetInventory.expectedSignedDriverBundles,
            signedInfCount: 10,
            appleBtInfPresent: true,
            appleBtBundlePresent: true,
            appleAgxWddmDir: "/tmp/AppleAgxWddm",
            appleAgxWddmPresent: true,
            borealisUmdDir: "/tmp/BorealisUMD",
            borealisVulkanIcdPresent: true,
            vulkanIcdPresent: false, // M4 Borealis ships vulkan_asahi.dll without legacy AppleAgxVk!
            bootGuardScriptPath: "/tmp/harden_windows_update.ps1",
            firmwareCollectorPath: nil
        )
        // 7 GiB ISO + 3 GiB base + 2 GiB Borealis UMDs = 12 GiB
        #expect(SafetyPolicy.computeStagingPartitionBytes(for: bigIso, assets: borealisAssets) == 12 * gib)

        // Dynamic APFS stub size: 2.5 GiB on macOS 15 vs 6.0 GiB on macOS 26+
        #expect(PartitionPlan.recommendedStubOsBytes(forMacOSVersion: "15.4") == 2_560 * mib)
        #expect(PartitionPlan.recommendedStubOsBytes(forMacOSVersion: "26.1") == 6_144 * mib)

        let container = makeContainer(totalGiB: 500, freeGiB: 200)
        let plan26 = try #require(SafetyPolicy.computeAutoPartitionPlan(
            container: container,
            requestedWinGiB: 80.0,
            autoSelect: false,
            stagingBytes: 12 * gib,
            macOSVersion: "26.1"
        ))
        #expect(plan26.stubOsBytes == 6_144 * mib)

        let hw26 = HardwareSnapshot(
            modelIdentifier: "Mac16,1",
            serialNumber: "M4TAHOE1",
            cpuBrand: "Apple M4",
            architecture: "arm64",
            ramBytes: 24 * gib,
            macOSVersion: "26.1",
            macOSBuild: "25B50",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac16,1", cpuBrand: "Apple M4"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: container,
            wimlibPath: nil,
            qemuImgPath: nil
        )
        var opts = InstallOptions()
        opts.mode = .live
        opts.confirmRealMacOSVolumeGroup = true

        let cmds = SafetyPolicy.buildExecutionPlan(
            hardware: hw26,
            image: bigIso,
            plan: plan26,
            assets: borealisAssets,
            options: opts
        )
        // macOS 26+: MUST NOT create hollow AsiWin stub OR copy to non-existent /Volumes/AsiWin!
        #expect(!cmds.contains { $0.arguments.contains(where: { $0.hasPrefix("/Volumes/AsiWin") }) })
        #expect(cmds.contains { cmd in cmd.stage == PipelineStage.stageBootStub && cmd.arguments.contains("/Volumes/WINESP/EFI/ASIWIN/Recovery") })
        // Guarded AppleAgxVk copy: MUST NOT emit AppleAgxVk copy when vulkanIcdPresent == false!
        #expect(!cmds.contains { $0.arguments.contains(where: { $0.contains("AppleAgxVk") }) })

        let privScript = InstallPipeline.renderPrivilegedScript(
            plannedCommands: cmds,
            options: opts,
            physicalDisk: "disk0",
            apfsPhysicalStore: "disk0s2",
            bootBinSourcePath: "/tmp/asiwin-t8132-boot.bin",
            bootBinName: "asiwin-t8132-boot.bin",
            macOSVersion: "26.1"
        )
        #expect(privScript.contains("HOLLOW_STUB_BLOCKED=1"))
        #expect(!privScript.contains("asiwin_provision_apfs_stub '/Volumes/AsiWin'"))
    }

    // MARK: - 31. Zero Hardcoded /dev/rdisk0s5, Dynamic Slices, Deterministic Wait-Mount, Fail-Closed GUIDs & ISO Rollback

    @Test("Execution plan & privileged script eliminate hardcoded /dev/rdisk0s5, use asiwin_wait_mount, fail-closed GUIDs, vault init & ISO rollback detach")
    func zeroHardcodedRdisk0s5AndDeterministicWaitMountAndFailClosedGuids() throws {
        let container = makeContainer(totalGiB: 500, freeGiB: 200)
        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: container, requestedWinGiB: 80.0, autoSelect: false))
        let hw = HardwareSnapshot(
            modelIdentifier: "Mac16,1",
            serialNumber: "DYN01",
            cpuBrand: "Apple M4",
            architecture: "arm64",
            ramBytes: 24 * gib,
            macOSVersion: "15.4",
            macOSBuild: "24E248",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac16,1", cpuBrand: "Apple M4"),
            sipStatus: "enabled",
            fileVaultEnabled: false,
            onACPower: true,
            batteryPercent: 100,
            localSnapshotsCount: 0,
            primaryContainer: container,
            wimlibPath: "/opt/homebrew/bin/wimlib-imagex",
            qemuImgPath: "/opt/homebrew/bin/qemu-img"
        )

        let images: [WindowsImageInfo] = [
            WindowsImageInfo(path: "/tmp/win11.iso", fileName: "win11.iso", kind: .iso, fileSizeBytes: 6 * gib, isARM64Verified: true, magicSummary: "ISO"),
            WindowsImageInfo(path: "/tmp/install.wim", fileName: "install.wim", kind: .wim, fileSizeBytes: 5 * gib, isARM64Verified: true, magicSummary: "WIM"),
            WindowsImageInfo(path: "/tmp/win11.qcow2", fileName: "win11.qcow2", kind: .qcow2, fileSizeBytes: 12 * gib, isARM64Verified: true, magicSummary: "QCOW2"),
            WindowsImageInfo(path: "/tmp/win11.img", fileName: "win11.img", kind: .rawImg, fileSizeBytes: 12 * gib, isARM64Verified: true, magicSummary: "RAW")
        ]

        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-dyn-slice-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        for img in images {
            let cmds = SafetyPolicy.buildExecutionPlan(hardware: hw, image: img, plan: plan, assets: nil, options: InstallOptions())
            for c in cmds {
                #expect(!c.renderedCommandLine.contains("/dev/rdisk0s5"), "Hardcoded /dev/rdisk0s5 found for \(img.kind.rawValue): \(c.renderedCommandLine)")
                #expect(SafetyPolicy.validateCommandSafety(c))
            }
            let script = InstallPipeline.renderPrivilegedScript(
                plannedCommands: cmds,
                options: InstallOptions(),
                physicalDisk: "disk0",
                apfsPhysicalStore: "disk0s2",
                reclaimScriptPath: "/tmp/reclaim_staging_partition.sh",
                bootBinSourcePath: "/tmp/asiwin-t8132-boot.bin",
                bootBinName: "asiwin-t8132-boot.bin",
                wimlibPath: hw.wimlibPath,
                signedDriversDir: "/tmp/wdk-signed",
                macOSVersion: "15.4"
            )
            #expect(!script.contains("/dev/rdisk0s5"))
            #expect(script.contains("asiwin_wait_mount"))
            #expect(script.contains("asiwin_resolve_new_slice"))
            #expect(script.contains("asiwin_init_el2_vault"))
            #expect(script.contains("asiwin_is_valid_uuid"))
            #expect(script.contains("Fail-closed abort"))
            #expect(script.contains("/Volumes/ASIWIN_ISO"))
            #expect(script.contains("hdiutil detach -force \"/Volumes/ASIWIN_ISO\""))
            #expect(script.contains("boot/boot.sdi"))
            #expect(script.contains("EFI/Microsoft/Boot/boot.sdi"))
            #expect(script.contains("EFI/Microsoft/Boot/BCD"))
            #expect(script.contains(BootConfigGenerator.bootCfgFileName))
            #expect(script.contains(Phase2DeployGenerator.healthServiceScriptFileName))
            #expect(script.contains("USER_RECLAIM_SCRIPT"))

            let scriptPath = tmp.appendingPathComponent("check-\(img.kind.rawValue).sh")
            try script.write(to: scriptPath, atomically: true, encoding: .utf8)
            let syntax = HardwareInspector.runReadOnlyCommand("/bin/bash", arguments: ["-n", scriptPath.path])
            #expect(syntax.exitCode == 0, "bash -n failed for \(img.kind.rawValue): \(syntax.stderr)")
        }
    }

    // MARK: - 32. Modernized Unattend.xml (International-Core, Conditional UILanguage, BitLocker, -Online -BootProfile, Scrub)

    @Test("Unattend.xml removes deprecated SkipMachineOOBE/SkipUserOOBE, adds International-Core with conditional UILanguage, BitLocker policy, and password scrub")
    func unattendXmlModernizedOOBEInternationalBitLockerAndScrub() throws {
        // Case 1: Russian user locale on English ISO -> MUST OMIT <UILanguage> to avoid OOBE crash!
        var optsEnIso = InstallOptions()
        optsEnIso.bootProfile = .securityDevNV2
        optsEnIso.whqlSigned = false
        optsEnIso.windowsSetupConfig = WindowsSetupConfig(
            username: "Nikita",
            displayName: "Никита С.",
            computerName: "ASIWIN-M4",
            password: RedactedSecret("Pass123!"),
            passwordConfirmation: RedactedSecret("Pass123!"),
            locale: "ru-RU",
            detectedWimUILanguage: "en-US",
            keyboardLayouts: [.usEnglish, .russian],
            timezone: "Europe/Moscow",
            bitLockerPolicy: .disabledPreventAutoEncrypt
        )
        let manifestEnIso = Phase2DeployGenerator.makeDeployManifest(hardware: nil, image: nil, options: optsEnIso)
        #expect(manifestEnIso.uiLanguage == nil)
        let xmlEn = Phase2DeployGenerator.renderUnattendXml(manifest: manifestEnIso, password: optsEnIso.windowsSetupConfig.password)
        let docEn = try XMLDocument(xmlString: xmlEn, options: [])
        #expect(docEn.rootElement()?.name == "unattend")
        #expect(!xmlEn.contains("SkipMachineOOBE"))
        #expect(!xmlEn.contains("SkipUserOOBE"))
        #expect(xmlEn.contains("Microsoft-Windows-International-Core"))
        #expect(xmlEn.contains("<InputLocale>0409:00000409;0419:00000419</InputLocale>"))
        #expect(xmlEn.contains("<SystemLocale>ru-RU</SystemLocale>"))
        #expect(xmlEn.contains("<UserLocale>ru-RU</UserLocale>"))
        #expect(!xmlEn.contains("<UILanguage>"))
        #expect(xmlEn.contains("<ComputerName>ASIWIN-M4</ComputerName>"))
        #expect(xmlEn.contains("<DisplayName>Никита С.</DisplayName>"))
        #expect(xmlEn.contains("PreventDeviceEncryption /t REG_DWORD /d 1"))
        #expect(xmlEn.contains("harden_windows_update.ps1 -Online -BootProfile security_nv2"))
        #expect(xmlEn.contains("AsiWinHealthSvc.ps1"))
        #expect(xmlEn.contains("Scrub Unattend.xml password traces"))

        // Case 2: Russian user locale on Russian ISO + BitLocker TPM auto-unlock -> MUST emit <UILanguage>ru-RU</UILanguage> and omit PreventDeviceEncryption!
        var optsRuIso = optsEnIso
        optsRuIso.whqlSigned = true
        optsRuIso.windowsSetupConfig.detectedWimUILanguage = "ru-RU"
        optsRuIso.windowsSetupConfig.bitLockerPolicy = .tpmAutoUnlockWithVault
        let manifestRuIso = Phase2DeployGenerator.makeDeployManifest(hardware: nil, image: nil, options: optsRuIso)
        #expect(manifestRuIso.uiLanguage == "ru-RU")
        let xmlRu = Phase2DeployGenerator.renderUnattendXml(manifest: manifestRuIso)
        let docRu = try XMLDocument(xmlString: xmlRu, options: [])
        #expect(docRu.rootElement()?.name == "unattend")
        #expect(xmlRu.contains("<UILanguage>ru-RU</UILanguage>"))
        #expect(!xmlRu.contains("PreventDeviceEncryption"))
        #expect(xmlRu.contains("-Online -BootProfile security_nv2 -WhqlSigned"))
    }

    // MARK: - 33. AsiWinHealthSvc.ps1 Verification & Gated Reclaim Markers

    @Test("AsiWinHealthSvc.ps1 checks drivers, Vulkan ICD, locale-independent BCD 250000f0, EL2 vault, confirms A/B slot, calls BOOT_HEALTHY, and gates completion marker on PASS")
    func asiWinHealthServiceGatedReclaimAndSlotConfirmation() throws {
        var opts = InstallOptions()
        opts.bootProfile = .securityDevNV2
        let manifest = Phase2DeployGenerator.makeDeployManifest(hardware: nil, image: nil, options: opts)
        let script = Phase2DeployGenerator.renderHealthServiceScript(manifest: manifest)

        #expect(script.contains("AppleAns"))
        #expect(script.contains("AppleInput"))
        #expect(script.contains("MSFT0101"))
        #expect(script.contains("HKLM:\\SOFTWARE\\Khronos\\Vulkan\\Drivers"))
        #expect(script.contains("250000f0"))
        #expect(script.contains("$expectedHvType = 1"))
        #expect(script.contains(PartitionPlan.el2VaultGptTypeGuid))
        #expect(script.contains("C:\\AsiWin\\health_report.json"))
        #expect(script.contains("if (-not $allPassed)"))
        #expect(script.contains("boot_slots.json"))
        #expect(script.contains("confirmed_good = $true"))
        #expect(script.contains("--boot-healthy"))
        #expect(script.contains("ASIWIN_INSTALL_COMPLETE.json"))
        #expect(script.contains("install_complete.flag"))

        // Verify failure exit happens BEFORE emitting completion markers!
        let failGate = try #require(script.range(of: "if (-not $allPassed)"))
        let markerWrite = try #require(script.range(of: "Set-Content -LiteralPath (Join-Path $tmpDrive \"ASIWIN_INSTALL_COMPLETE.json\")"))
        #expect(failGate.upperBound < markerWrite.lowerBound)
    }

    // MARK: - 34. Phase-2 .ps1 & .cmd Profile B (NV2), 5-Entry BCD ({asiwin-thin-el2}), SpBcd CMD Patcher, Dispose, M4 ISP & Linter

    @Test("Phase-2 .ps1 & .cmd support Profile B NV2 (Tier-B vs WHQL), 5-entry BCD with {asiwin-thin-el2}, locale-independent scanning, SpBcd CMD patcher, Dispose(), stray AppleBt strip & M4 ISP aliases")
    func phase2ScriptsLocaleIndependentSpBcdDisposeM4IspAnd5EntryBCD() throws {
        var optsTierB = InstallOptions()
        optsTierB.bootProfile = .securityDevNV2
        optsTierB.whqlSigned = false
        let mTierB = Phase2DeployGenerator.makeDeployManifest(hardware: nil, image: nil, options: optsTierB)

        let ps1B = Phase2DeployGenerator.renderPhase2WinPEDeployScript(manifest: mTierB)
        let cmdB = Phase2DeployGenerator.renderPhase2WinPEDeployCmd(manifest: mTierB)

        // Profile B Tier-B: hypervisorlaunchtype=auto, vsmlaunchtype=off (prevents 0x7B BSOD!), testsigning=on, guaranteed Thin-EL2 fallback!
        #expect(ps1B.contains("hypervisorlaunchtype auto"))
        #expect(ps1B.contains("vsmlaunchtype off"))
        #expect(ps1B.contains("testsigning on"))
        #expect(ps1B.contains("Windows 11 ARM64 (AsiWin Thin-EL2 Fallback)"))
        #expect(ps1B.contains(".Dispose()"))
        #expect(ps1B.contains("AppleWlanBt\\AppleBt.inf"))
        #expect(ps1B.contains("isp-setfile-j713.bin"))
        #expect(ps1B.contains("isp-setfile-j715.bin"))
        #expect(ps1B.contains("isp-setfile-j616.bin"))
        #expect(ps1B.contains("harden_windows_update.ps1"))
        #expect(ps1B.contains("-OfflineRoot \"W:\\\""))
        #expect(ps1B.contains("DirtyBitSet"))
        #expect(!ps1B.contains("NOT Dirty"))

        // Pure-WinPE .cmd checks: locale-independent (ZERO English "Disk"/"Partition"/"Type"/"Volume"/"NOT Dirty" matching!)
        #expect(cmdB.contains("hypervisorlaunchtype auto"))
        #expect(cmdB.contains("vsmlaunchtype off"))
        #expect(cmdB.contains("testsigning on"))
        #expect(cmdB.contains("AsiWin Thin-EL2 Fallback"))
        #expect(cmdB.contains(":is_uint"))
        #expect(cmdB.contains(":is_guid"))
        #expect(cmdB.contains(":extract_first_guid"))
        #expect(cmdB.contains(":patch_specialize_spbcd"))
        #expect(cmdB.contains("find.exe /V /I \"spbcd.dll\""))
        #expect(cmdB.contains("AppleWlanBt\\AppleBt.inf"))
        #expect(cmdB.contains("isp-setfile-j713.bin"))
        #expect(cmdB.contains("isp-setfile-j616.bin"))
        #expect(cmdB.contains(PartitionPlan.el2VaultGptTypeGuid))
        #expect(!cmdB.contains("if /I \"%%A\"==\"Disk\""))
        #expect(!cmdB.contains("if /I \"%%A\"==\"Partition\""))
        #expect(!cmdB.contains("if /I \"%%A\"==\"Type\""))
        #expect(!cmdB.contains("if /I \"%%B\"==\"Volume\""))
        #expect(!cmdB.contains("NOT Dirty"))

        // Profile B WHQL-signed: vsmlaunchtype=auto, testsigning=off!
        var optsWhql = optsTierB
        optsWhql.whqlSigned = true
        let mWhql = Phase2DeployGenerator.makeDeployManifest(hardware: nil, image: nil, options: optsWhql)
        let cmdWhql = Phase2DeployGenerator.renderPhase2WinPEDeployCmd(manifest: mWhql)
        #expect(cmdWhql.contains("hypervisorlaunchtype auto"))
        #expect(cmdWhql.contains("vsmlaunchtype auto"))
        #expect(cmdWhql.contains("testsigning off"))

        // Run tools/lint_winpe_cmd.py against BOTH Profile B Tier-B and WHQL .cmd scripts!
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-lint-nv2-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }
        let cmdBFile = tmp.appendingPathComponent("nv2_tierb.cmd")
        let cmdWFile = tmp.appendingPathComponent("nv2_whql.cmd")
        try cmdB.write(to: cmdBFile, atomically: true, encoding: .utf8)
        try cmdWhql.write(to: cmdWFile, atomically: true, encoding: .utf8)

        let repoLinter = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("tools/lint_winpe_cmd.py").path
        if fm.fileExists(atPath: repoLinter) {
            let lintRes = HardwareInspector.runReadOnlyCommand("/usr/bin/python3", arguments: [repoLinter, cmdBFile.path, cmdWFile.path])
            #expect(lintRes.exitCode == 0, "lint_winpe_cmd.py failed on Profile B CMD: \(lintRes.stdout)\n\(lintRes.stderr)")
        }
    }

    // MARK: - 35. ImageInspector Binary ARM64 Verification, WIM Embedded XML Language & Stray AppleBt.inf Detection

    @Test("ImageInspector drops banned l4-stage path, detects stray AppleWlanBt/AppleBt.inf, and verifies binary PE 0xAA64 & WIM <ARCH>12</ARCH>/<DEFAULT> language")
    func imageInspectorBinaryARM64AndWimLanguageAndStrayBtInf() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-img-bin-\(UUID().uuidString)", isDirectory: true)
        let repo = tmp.appendingPathComponent("repo", isDirectory: true)
        let driversDir = repo.appendingPathComponent("drivers/wdk-signed", isDirectory: true)
        let wlanBtDir = driversDir.appendingPathComponent("AppleWlanBt", isDirectory: true)
        try fm.createDirectory(at: wlanBtDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: driversDir.appendingPathComponent("AppleAns", isDirectory: true), withIntermediateDirectories: true)
        try Data("stub".utf8).write(to: driversDir.appendingPathComponent("AppleAns/AppleAns.inf"))
        try Data("stub".utf8).write(to: driversDir.appendingPathComponent("AppleAns/AppleAns.sys"))
        try Data("stub".utf8).write(to: driversDir.appendingPathComponent("AppleAns/appleans.cat"))
        try Data("stub".utf8).write(to: wlanBtDir.appendingPathComponent("AppleWlanBt.inf"))
        try Data("stub".utf8).write(to: wlanBtDir.appendingPathComponent("AppleWlanBt.sys"))
        try Data("stub".utf8).write(to: wlanBtDir.appendingPathComponent("applewlanbt.cat"))
        // Plant stray AppleBt.inf inside AppleWlanBt/ WITHOUT standalone AppleBt/ directory
        try Data("stray".utf8).write(to: wlanBtDir.appendingPathComponent("AppleBt.inf"))
        defer { try? fm.removeItem(at: tmp) }

        let emptyVols = tmp.appendingPathComponent("empty-vols", isDirectory: true)
        try fm.createDirectory(at: emptyVols, withIntermediateDirectories: true)
        let inv = ImageInspector.discoverAssets(
            hardware: nil,
            customRepoRoot: repo.path,
            bundleURL: tmp,
            volumesRoot: emptyVols,
            includeSystemFallbacks: false
        )
        #expect(inv.strayAppleBtInfInWlanBt == true)
        #expect(inv.appleBtBundlePresent == false)
        #expect(inv.signedDriversDir != "/Volumes/w11-dev/l4-stage/wdk-signed")

        // Verify PE 0xAA64 vs 0x8664 binary detection
        var peArm64 = Data(repeating: 0, count: 256)
        peArm64[0] = 0x4D; peArm64[1] = 0x5A // "MZ"
        peArm64[0x3C] = 0x80 // e_lfanew = 0x80
        peArm64[0x80] = 0x50; peArm64[0x81] = 0x45 // "PE\0\0"
        peArm64[0x84] = 0x64; peArm64[0x85] = 0xAA // IMAGE_FILE_MACHINE_ARM64 (0xAA64)
        #expect(ImageInspector.detectPEArchitecture(data: peArm64) == "ARM64")

        var peX64 = peArm64
        peX64[0x84] = 0x64; peX64[0x85] = 0x86 // IMAGE_FILE_MACHINE_AMD64 (0x8664)
        #expect(ImageInspector.detectPEArchitecture(data: peX64) == "x64")

        // Synthetic WIM with embedded UTF-16LE XML (<ARCH>12</ARCH> + <DEFAULT>ru-RU</DEFAULT>) renamed WITHOUT "arm64"!
        func makeSyntheticWim(arch: Int, lang: String, name: String) throws -> URL {
            let xml = "<WIM><IMAGE INDEX=\"1\"><NAME>Windows 11 Pro</NAME><WINDOWS><ARCH>\(arch)</ARCH><LANGUAGES><LANGUAGE>\(lang)</LANGUAGE><DEFAULT>\(lang)</DEFAULT></LANGUAGES></WINDOWS></IMAGE></WIM>"
            let xmlBytes = Data([0xFF, 0xFE]) + Data(xml.utf16.flatMap { [UInt8($0 & 0xFF), UInt8(($0 >> 8) & 0xFF)] })
            var wim = Data(repeating: 0, count: 208)
            wim.replaceSubrange(0..<8, with: Data([0x4D, 0x53, 0x57, 0x49, 0x4D, 0x00, 0x00, 0x00]))
            let xmlOffset: UInt64 = 208
            let xmlSize: UInt64 = UInt64(xmlBytes.count)
            // WIM rhXmlData at offset 72: 8-byte size (56-bit low) + 8-byte offset + 8-byte origSize
            for i in 0..<7 { wim[72 + i] = UInt8((xmlSize >> (8 * i)) & 0xFF) }
            for i in 0..<8 { wim[80 + i] = UInt8((xmlOffset >> (8 * i)) & 0xFF) }
            for i in 0..<8 { wim[88 + i] = UInt8((xmlSize >> (8 * i)) & 0xFF) }
            wim.append(xmlBytes)
            let url = tmp.appendingPathComponent(name)
            try wim.write(to: url)
            return url
        }

        let ruArmWim = try makeSyntheticWim(arch: 12, lang: "ru-RU", name: "custom_russian_install.wim")
        let inspectedArm = ImageInspector.inspectImage(at: ruArmWim)
        #expect(inspectedArm.isARM64Verified == true)
        #expect(inspectedArm.detectedUILanguage == "ru-RU")
        #expect(inspectedArm.editions.first?.defaultLanguage == "ru-RU")

        // x64 WIM disguised with "arm64" in filename MUST be rejected!
        let fakeX64Wim = try makeSyntheticWim(arch: 9, lang: "en-US", name: "win11_arm64_fake.wim")
        let inspectedX64 = ImageInspector.inspectImage(at: fakeX64Wim)
        #expect(inspectedX64.isARM64Verified == false)
    }

    // MARK: - 36. StagingReclaimManager: No Premature Phase-2 Trigger, Disk-Scoped List & Privileged LaunchDaemon

    @Test("StagingReclaimManager ignores ASIWIN_PHASE2_COMPLETE.json, scopes diskutil list to PHYSICAL_DISK, protects VAULT, and renders valid LaunchDaemon plist")
    func stagingReclaimDaemonAndNoPrematurePhase2Trigger() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-reclaim-v3-\(UUID().uuidString)", isDirectory: true)
        let fakeMount = tmp.appendingPathComponent("ASIWIN_TMP", isDirectory: true)
        try fm.createDirectory(at: fakeMount, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        // Plant ONLY ASIWIN_PHASE2_COMPLETE.json -> MUST NOT count as post-OOBE completion!
        try Data("{\"status\":\"phase2_deployed\"}\n".utf8).write(to: fakeMount.appendingPathComponent("ASIWIN_PHASE2_COMPLETE.json"))

        let listPlist: [String: Any] = [
            "AllDisksAndPartitions": [[
                "DeviceIdentifier": "disk0",
                "Partitions": [
                    ["DeviceIdentifier": "disk0s1", "VolumeName": "iSCPreboot", "Content": "Apple_APFS_ISC", "Size": NSNumber(value: 524 * mib)],
                    ["DeviceIdentifier": "disk0s2", "VolumeName": "Macintosh HD", "Content": "Apple_APFS", "Size": NSNumber(value: 200 * gib)],
                    ["DeviceIdentifier": "disk0s4", "VolumeName": "ASIWIN_TMP", "Content": "Microsoft Basic Data", "Size": NSNumber(value: 10 * gib), "MountPoint": fakeMount.path],
                    ["DeviceIdentifier": "disk0s5", "VolumeName": "WINESP", "Content": "EFI", "Size": NSNumber(value: 512 * mib)]
                ]
            ]]
        ]
        let listData = try PropertyListSerialization.data(fromPropertyList: listPlist, format: .xml, options: 0)
        let fakeContainers = [makeContainer(totalGiB: 256, freeGiB: 100)]
        let stagingBeforeOobe = try #require(HardwareInspector.parseStagingPartition(diskListPlistData: listData, containers: fakeContainers, winEspMountPoint: tmp.appendingPathComponent("WINESP").path))
        #expect(stagingBeforeOobe.completionMarkerPresent == false)

        // Now plant post-OOBE ASIWIN_INSTALL_COMPLETE.json -> MUST detect completion!
        try Data("{\"status\":\"completed\"}\n".utf8).write(to: fakeMount.appendingPathComponent("ASIWIN_INSTALL_COMPLETE.json"))
        let stagingAfterOobe = try #require(HardwareInspector.parseStagingPartition(diskListPlistData: listData, containers: fakeContainers, winEspMountPoint: tmp.appendingPathComponent("WINESP").path))
        #expect(stagingAfterOobe.completionMarkerPresent == true)

        // Reclaim script MUST NOT check ASIWIN_PHASE2_COMPLETE.json, MUST scope diskutil list to $PHYSICAL_DISK, protect VAULT, and pass bash -n!
        let reclaimSh = StagingReclaimManager.renderReclaimScript(
            apfsPhysicalStore: "disk0s2",
            launchAgentPlistPath: "/tmp/com.asiwin.postinstall-reclaim.plist",
            logPath: StagingReclaimManager.privilegedReclaimLogPath
        )
        #expect(!reclaimSh.contains("ASIWIN_PHASE2_COMPLETE.json"))
        #expect(!reclaimSh.contains("phase2_complete.flag"))
        #expect(reclaimSh.contains("ASIWIN_INSTALL_COMPLETE.json"))
        #expect(reclaimSh.contains("install_complete.flag"))
        #expect(reclaimSh.contains("diskutil list \"$PHYSICAL_DISK\""))
        #expect(reclaimSh.contains("ASIWIN_EL2_VAULT"))
        #expect(reclaimSh.contains(PartitionPlan.el2VaultGptTypeGuid.lowercased()))

        let shURL = tmp.appendingPathComponent("reclaim.sh")
        try reclaimSh.write(to: shURL, atomically: true, encoding: .utf8)
        let syntax = HardwareInspector.runReadOnlyCommand("/bin/bash", arguments: ["-n", shURL.path])
        #expect(syntax.exitCode == 0, "reclaim script bash -n failed: \(syntax.stderr)")

        // LaunchDaemon plist MUST parse as valid XML plist with root script path
        let daemonPlistXML = try StagingReclaimManager.renderLaunchDaemonPlist()
        let parsed = try PropertyListSerialization.propertyList(from: Data(daemonPlistXML.utf8), options: [], format: nil) as? [String: Any]
        #expect(parsed?["Label"] as? String == StagingReclaimManager.launchDaemonLabel)
        #expect((parsed?["ProgramArguments"] as? [String])?.contains(StagingReclaimManager.privilegedReclaimScriptPath) == true)
    }

    // MARK: - 37. InstallerController Account Validation Gate & Serialized Stage Progress

    @Test("InstallerController blocks canStartInstall on invalid Windows account and drains serialized Dry-Run stage updates without race")
    func installerControllerAccountValidationAndSerializedProgress() async throws {
        let controller = await MainActor.run {
            let c = InstallerController(autoStartTelemetryBridge: false)
            c.dryRunStepDelayMs = 1
            let container = makeContainer(totalGiB: 500, freeGiB: 200)
            c.hardware = HardwareSnapshot(
                modelIdentifier: "Mac16,1",
                serialNumber: "CTRL01",
                cpuBrand: "Apple M4",
                architecture: "arm64",
                ramBytes: 24 * gib,
                macOSVersion: "15.4",
                macOSBuild: "24E248",
                socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac16,1", cpuBrand: "Apple M4"),
                sipStatus: "enabled",
                fileVaultEnabled: false,
                onACPower: true,
                batteryPercent: 100,
                localSnapshotsCount: 0,
                primaryContainer: container,
                wimlibPath: nil,
                qemuImgPath: nil
            )
            c.selectedImage = WindowsImageInfo(
                path: "/tmp/Win11_ARM64.iso",
                fileName: "Win11_ARM64.iso",
                kind: .iso,
                fileSizeBytes: 6 * gib,
                isARM64Verified: true,
                magicSummary: "UDF ISO"
            )
            c.options.mode = .dryRun
            c.autoSelectOptimalPartition()
            return c
        }

        // Invalid account (reserved name CON + all-numeric computer name + password mismatch) MUST block canStartInstall!
        await MainActor.run {
            controller.updateWindowsSetupConfig(WindowsSetupConfig(
                username: "CON",
                computerName: "12345",
                password: RedactedSecret("abc"),
                passwordConfirmation: RedactedSecret("xyz")
            ))
        }
        let blockedState = await MainActor.run {
            (controller.hasAccountValidationErrors, controller.accountValidationErrors.count, controller.canStartInstall)
        }
        #expect(blockedState.0 == true)
        #expect(blockedState.1 >= 3)
        #expect(blockedState.2 == false)

        // Fix account -> canStartInstall becomes true and Dry-Run finishes cleanly with ALL 6 stages .succeeded
        await MainActor.run {
            controller.updateWindowsSetupConfig(WindowsSetupConfig(
                username: "Nikita",
                computerName: "ASIWIN-M4",
                password: RedactedSecret("SafePass1"),
                passwordConfirmation: RedactedSecret("SafePass1")
            ))
        }
        let ready = await MainActor.run { controller.canStartInstall }
        #expect(ready == true)

        await controller.startInstallation()
        let finalState = await MainActor.run {
            (controller.isInstalling, controller.installFinished, controller.installSucceeded, controller.overallProgress, controller.stageStates.map(\.status))
        }
        #expect(finalState.0 == false)
        #expect(finalState.1 == true)
        #expect(finalState.2 == true)
        #expect(finalState.3 == 1.0)
        #expect(finalState.4.allSatisfy { $0 == .succeeded })
    }

    // MARK: - 38. DevTelemetryBridge set_boot_profile & set_windows_account Remote Commands

    @Test("DevTelemetryBridge supports set_boot_profile and set_windows_account commands with strict validation and password redaction")
    func devTelemetryBridgeBootProfileAndWindowsAccountCommands() async throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-bridge-v3-\(UUID().uuidString)", isDirectory: true)
        defer { try? fm.removeItem(at: tmp) }

        let controller = await MainActor.run { InstallerController(autoStartTelemetryBridge: false) }
        let bridge = DevTelemetryBridge(controller: controller, preferredPort: 0, enableBonjour: false, logsDirectory: tmp, token: "v3-tok")
        await MainActor.run { controller.attachTelemetryBridge(bridge) }
        bridge.start()
        defer { bridge.stop() }
        for _ in 0..<40 where bridge.boundPort == nil {
            try await Task.sleep(nanoseconds: 25_000_000)
        }
        let port = try #require(bridge.boundPort)
        let cmdURL = URL(string: "http://127.0.0.1:\(port)/cmd")!
        let statusURL = URL(string: "http://127.0.0.1:\(port)/status")!

        let sessionCfg = URLSessionConfiguration.ephemeral
        sessionCfg.timeoutIntervalForRequest = 5
        let session = URLSession(configuration: sessionCfg)
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601

        // 1. set_boot_profile -> security_nv2
        var profReq = URLRequest(url: cmdURL)
        profReq.httpMethod = "POST"
        profReq.setValue("application/json", forHTTPHeaderField: "Content-Type")
        profReq.httpBody = Data("{\"action\":\"set_boot_profile\",\"bootProfile\":\"security_nv2\",\"whqlSigned\":true}".utf8)
        let (profData, profResp) = try await session.data(for: profReq)
        #expect((profResp as? HTTPURLResponse)?.statusCode == 200)
        let profDecoded = try decoder.decode(BridgeCommandResponse.self, from: profData)
        #expect(profDecoded.ok)
        #expect(profDecoded.bootProfile == "security_nv2")
        #expect(profDecoded.winFlagsHex == "0x00000007f3cf13bf")

        // 2. set_windows_account with invalid reserved username "Administrator" -> HTTP 400 + accountValidationErrors
        var badAcctReq = URLRequest(url: cmdURL)
        badAcctReq.httpMethod = "POST"
        badAcctReq.setValue("application/json", forHTTPHeaderField: "Content-Type")
        badAcctReq.httpBody = Data("{\"action\":\"set_windows_account\",\"username\":\"Administrator\",\"computerName\":\"ASIWIN-M4\"}".utf8)
        let (badAcctData, badAcctResp) = try await session.data(for: badAcctReq)
        #expect((badAcctResp as? HTTPURLResponse)?.statusCode == 400)
        let badAcctDecoded = try decoder.decode(BridgeCommandResponse.self, from: badAcctData)
        #expect(!badAcctDecoded.ok)
        #expect(!(badAcctDecoded.accountValidationErrors ?? []).isEmpty)

        // 3. set_windows_account with valid account + secret password -> HTTP 200, password NEVER echoed or present in /status!
        let bridgeSecret = "BridgeOnlySecret!99"
        var goodAcctReq = URLRequest(url: cmdURL)
        goodAcctReq.httpMethod = "POST"
        goodAcctReq.setValue("application/json", forHTTPHeaderField: "Content-Type")
        goodAcctReq.httpBody = Data("{\"action\":\"set_windows_account\",\"username\":\"Nikita\",\"displayName\":\"Никита\",\"computerName\":\"ASIWIN-M4\",\"locale\":\"ru-RU\",\"keyboardLayouts\":[\"US\",\"RU\"],\"password\":\"\(bridgeSecret)\",\"passwordConfirmation\":\"\(bridgeSecret)\"}".utf8)
        let (goodAcctData, goodAcctResp) = try await session.data(for: goodAcctReq)
        #expect((goodAcctResp as? HTTPURLResponse)?.statusCode == 200)
        let goodAcctText = String(decoding: goodAcctData, as: UTF8.self)
        #expect(!goodAcctText.contains(bridgeSecret))

        let (statusData, _) = try await session.data(from: statusURL)
        let statusText = String(decoding: statusData, as: UTF8.self)
        #expect(!statusText.contains(bridgeSecret))
        let status = try decoder.decode(BridgeStatusSnapshot.self, from: statusData)
        #expect(status.bootProfile == .securityDevNV2)
        #expect(status.winFlagsHex == "0x00000007f3cf13bf")
        #expect(status.windowsSetupConfig.username == "Nikita")
        #expect(status.windowsSetupConfig.computerName == "ASIWIN-M4")
        #expect(status.accountValidationErrors.isEmpty)
    }

    // MARK: - 39. Standalone SpecializeXmlPatcher Script, Unified SetupComplete.cmd & Schema v2/v3 Backward Compatibility

    @Test("SpecializeXmlPatcher standalone script, unified SetupComplete.cmd, and ASIWIN_DEPLOY.json v2/v3 compatibility work cleanly")
    func specializePatcherSetupCompleteAndManifestCompat() throws {
        let spScript = SpecializeXmlPatcher.renderStandaloneWinPEPatcherScript()
        #expect(spScript.contains("Invoke-AsiWinPatchSpecializeXml"))
        #expect(spScript.contains("Specialize.xml"))

        // SetupComplete.cmd for Tier-B test-signed + PreventDeviceEncryption
        var optsTierB = InstallOptions()
        optsTierB.whqlSigned = false
        optsTierB.windowsSetupConfig.bitLockerPolicy = .disabledPreventAutoEncrypt
        let mTierB = Phase2DeployGenerator.makeDeployManifest(hardware: nil, image: nil, options: optsTierB)
        let scTierB = Phase2DeployGenerator.renderSetupCompleteCmd(manifest: mTierB)
        #expect(scTierB.utf8.allSatisfy { $0 < 0x80 })
        #expect(scTierB.contains("\r\n"))
        #expect(scTierB.contains("BypassNRO"))
        #expect(scTierB.contains("HiberbootEnabled"))
        #expect(scTierB.contains("powercfg.exe /h off"))
        #expect(scTierB.contains("PreventDeviceEncryption"))
        #expect(scTierB.contains("AsiWinTestCert.cer"))
        #expect(scTierB.contains("AppleMediaMft.dll"))

        // SetupComplete.cmd for WHQL + BitLocker TPM auto-unlock
        var optsWhql = optsTierB
        optsWhql.whqlSigned = true
        optsWhql.windowsSetupConfig.bitLockerPolicy = .tpmAutoUnlockWithVault
        let mWhql = Phase2DeployGenerator.makeDeployManifest(hardware: nil, image: nil, options: optsWhql)
        let scWhql = Phase2DeployGenerator.renderSetupCompleteCmd(manifest: mWhql)
        #expect(!scWhql.contains("PreventDeviceEncryption"))
        #expect(!scWhql.contains("AsiWinTestCert.cer"))

        // Legacy schema v2 JSON MUST still decode into AsiWinDeployManifest without throwing!
        let legacyV2JSON = """
        {
          "schemaVersion": 2,
          "createdAt": "2026-01-01T00:00:00Z",
          "win11PartitionGuid": "11111111-2222-3333-4444-555555555511",
          "winEspPartitionGuid": "EEEEEEEE-2222-3333-4444-5555555555E5",
          "asiWinTmpPartitionGuid": "AAAAAAAA-2222-3333-4444-5555555555AA",
          "boardModel": "Mac14,2",
          "boardId": "j413",
          "socId": "t8112",
          "editionIndex": 1,
          "imageFileName": "install.wim",
          "imageRelativePath": "AsiWinStaging/sources/install.wim",
          "adminUser": "LegacyUser",
          "timezone": "UTC",
          "ramGiB": 15.3125,
          "hostRamGiB": 16,
          "screenWidth": 2560,
          "screenHeight": 1664,
          "speakerCount": 4,
          "winFlagsHex": "0x001F07FF",
          "bootBinName": "asiwin-t8112-boot.bin",
          "tpmtFirmwareName": "tpmtfw-j413.bin",
          "wlanBoardCodename": "hokkaido",
          "wlanAntennaSku": "X0"
        }
        """
        let decodedV2 = try Phase2DeployGenerator.decodeDeployManifest(from: Data(legacyV2JSON.utf8))
        #expect(decodedV2.schemaVersion == 2)
        #expect(decodedV2.username == "LegacyUser")
        #expect(decodedV2.adminUser == "LegacyUser")
        #expect(decodedV2.bootProfile == .gamingPerformance)
        #expect(decodedV2.whqlSigned == false)
        #expect(decodedV2.bitLockerPolicy == .disabledPreventAutoEncrypt)
    }

    // MARK: - 40. Synthetic ISO-9660 Binary PE Machine Check (Independent of Filename!)

    @Test("ImageInspector verifies ISO-9660 EFI/BOOT/BOOTAA64.EFI binary PE machine (0xAA64 vs 0x8664) regardless of filename")
    func isoBinaryPeMachineCheckWithoutFilenameHint() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-iso-pe-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        func writeLE32(_ buf: inout Data, at off: Int, _ val: UInt32) {
            buf[off] = UInt8(val & 0xFF)
            buf[off + 1] = UInt8((val >> 8) & 0xFF)
            buf[off + 2] = UInt8((val >> 16) & 0xFF)
            buf[off + 3] = UInt8((val >> 24) & 0xFF)
        }
        func makeDirRecord(name: String, extentLBA: UInt32, dataLen: UInt32, isDir: Bool) -> Data {
            let nameBytes = Data(name.utf8)
            var recLen = 33 + nameBytes.count
            if recLen % 2 != 0 { recLen += 1 }
            var rec = Data(repeating: 0, count: recLen)
            rec[0] = UInt8(recLen)
            writeLE32(&rec, at: 2, extentLBA)
            writeLE32(&rec, at: 10, dataLen)
            rec[25] = isDir ? 0x02 : 0x00
            rec[32] = UInt8(nameBytes.count)
            rec.replaceSubrange(33..<(33 + nameBytes.count), with: nameBytes)
            return rec
        }
        func buildMinimalISO(peMachine: UInt16, fileName: String) throws -> URL {
            // Sectors: 16=PVD, 17=Term, 18=RootDir(EFI), 19=EFIDir(BOOT), 20=BOOTDir(BOOTAA64.EFI;1), 21=PE binary
            var iso = Data(repeating: 0, count: 22 * 2048)
            let pvd = 16 * 2048
            iso[pvd] = 1
            iso.replaceSubrange((pvd + 1)..<(pvd + 6), with: Data("CD001".utf8))
            iso[pvd + 6] = 1
            // Root directory record inside PVD at offset 156: points to LBA 18, length 2048
            iso[pvd + 156] = 34
            writeLE32(&iso, at: pvd + 158, 18)
            writeLE32(&iso, at: pvd + 166, 2048)
            iso[pvd + 181] = 0x02
            // Sector 17: Volume Descriptor Set Terminator
            let term = 17 * 2048
            iso[term] = 255
            iso.replaceSubrange((term + 1)..<(term + 6), with: Data("CD001".utf8))
            // Sector 18: Root directory -> EFI (LBA 19)
            let efiRec = makeDirRecord(name: "EFI", extentLBA: 19, dataLen: 2048, isDir: true)
            iso.replaceSubrange((18 * 2048)..<(18 * 2048 + efiRec.count), with: efiRec)
            // Sector 19: EFI directory -> BOOT (LBA 20)
            let bootRec = makeDirRecord(name: "BOOT", extentLBA: 20, dataLen: 2048, isDir: true)
            iso.replaceSubrange((19 * 2048)..<(19 * 2048 + bootRec.count), with: bootRec)
            // Sector 20: BOOT directory -> BOOTAA64.EFI;1 (LBA 21, 512 bytes)
            let peRec = makeDirRecord(name: "BOOTAA64.EFI;1", extentLBA: 21, dataLen: 512, isDir: false)
            iso.replaceSubrange((20 * 2048)..<(20 * 2048 + peRec.count), with: peRec)
            // Sector 21: PE header with target machine
            let peBase = 21 * 2048
            iso[peBase] = 0x4D; iso[peBase + 1] = 0x5A
            iso[peBase + 0x3C] = 0x80
            iso[peBase + 0x80] = 0x50; iso[peBase + 0x81] = 0x45
            iso[peBase + 0x84] = UInt8(peMachine & 0xFF)
            iso[peBase + 0x85] = UInt8((peMachine >> 8) & 0xFF)

            let url = tmp.appendingPathComponent(fileName)
            try iso.write(to: url)
            return url
        }

        // Renamed Russian ISO with ZERO "arm64" in filename -> MUST verify ARM64 from binary PE 0xAA64!
        let ruIsoURL = try buildMinimalISO(peMachine: 0xAA64, fileName: "windows11_russian_custom.iso")
        let ruInfo = ImageInspector.inspectImage(at: ruIsoURL)
        #expect(ruInfo.kind == .iso)
        #expect(ruInfo.isARM64Verified == true)

        // Fake x64 ISO named "win11_arm64_fake.iso" -> MUST be rejected from binary PE 0x8664!
        let fakeIsoURL = try buildMinimalISO(peMachine: 0x8664, fileName: "win11_arm64_fake.iso")
        let fakeInfo = ImageInspector.inspectImage(at: fakeIsoURL)
        #expect(fakeInfo.kind == .iso)
        #expect(fakeInfo.isARM64Verified == false)
    }

    // MARK: - 41. StagingInstallState Schema v3 Round-Trip & Legacy v2 Compatibility

    @Test("StagingInstallState schema v3 round-trips bootProfile & el2VaultPartitionGuid and decodes legacy v2 cleanly")
    func stagingInstallStateV3RoundTripAndV2Compat() throws {
        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: makeContainer(totalGiB: 500, freeGiB: 200), requestedWinGiB: nil, autoSelect: true))
        var opts = InstallOptions()
        opts.bootProfile = .securityDevNV2
        let state = StagingReclaimManager.makeInstallState(hardware: nil, plan: plan, options: opts)
        #expect(state.schemaVersion == 3)
        #expect(state.bootProfile == .securityDevNV2)
        #expect(state.el2VaultPartitionGuid == Phase2DeployGenerator.placeholderVaultGuid)

        let json = try StagingReclaimManager.renderInstallStateJSON(state)
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        let decoded = try decoder.decode(StagingInstallState.self, from: Data(json.utf8))
        #expect(decoded.schemaVersion == 3)
        #expect(decoded.bootProfile == .securityDevNV2)
        #expect(decoded.el2VaultPartitionGuid == Phase2DeployGenerator.placeholderVaultGuid)

        let legacyV2 = """
        {
          "schemaVersion": 2,
          "createdAt": "2026-01-01T00:00:00Z",
          "socId": "t8112",
          "modelIdentifier": "Mac14,2",
          "apfsPhysicalStore": "disk0s2",
          "physicalDisk": "disk0",
          "targetVolumeName": "Macintosh HD",
          "stagingVolumeName": "ASIWIN_TMP",
          "stagingSizeBytes": 8589934592,
          "win11SizeBytes": 68719476736,
          "bootBinName": "asiwin-t8112-boot.bin",
          "el2FlagsHex": "0x001F07FF",
          "expectedCompletionMarkerPath": "ASIWIN_INSTALL_COMPLETE.json",
          "expectedWinEspMarkerPath": "EFI/ASIWIN/install_complete.flag",
          "cleanupPending": true
        }
        """
        let decodedV2 = try decoder.decode(StagingInstallState.self, from: Data(legacyV2.utf8))
        #expect(decodedV2.schemaVersion == 2)
        #expect(decodedV2.bootProfile == .gamingPerformance)
        #expect(decodedV2.el2VaultPartitionGuid == nil)
    }

    // MARK: - 42. Keyboard Layouts, Locale Defaults & Case-Insensitive UILanguage Match

    @Test("WindowsKeyboardLayout defaults to US+RU for Russian locale and matchedUILanguageForUnattend matches case-insensitively")
    func windowsKeyboardLayoutsLocaleDefaultsAndUnattendStrings() {
        let ruDefaults = WindowsKeyboardLayout.defaultLayouts(forLocale: "ru-RU")
        #expect(ruDefaults.map(\.klid) == ["0409:00000409", "0419:00000419"])
        let enDefaults = WindowsKeyboardLayout.defaultLayouts(forLocale: "en-US")
        #expect(enDefaults.map(\.klid) == ["0409:00000409"])

        var cfg = WindowsSetupConfig(locale: "ru-RU", detectedWimUILanguage: "RU-ru", keyboardLayouts: ruDefaults)
        #expect(cfg.inputLocaleString == "0409:00000409;0419:00000419")
        #expect(cfg.matchedUILanguageForUnattend == "RU-ru")

        cfg.detectedWimUILanguage = "en-US"
        #expect(cfg.matchedUILanguageForUnattend == nil)

        cfg.detectedWimUILanguage = nil
        #expect(cfg.matchedUILanguageForUnattend == nil)
    }

    // MARK: - 43. SafetyPolicy Preflight Checks for Boot Profile, Windows Account & Stray AppleBt.inf

    @Test("SafetyPolicy preflight warns on NV2 for non-M4, blocks invalid Windows account, and warns on stray AppleWlanBt/AppleBt.inf")
    func safetyPolicyPreflightFlagsBootProfileAndInvalidAccountAndStrayBtInf() throws {
        let container = makeContainer(totalGiB: 500, freeGiB: 200)
        let plan = try #require(SafetyPolicy.computeAutoPartitionPlan(container: container, requestedWinGiB: nil, autoSelect: true))
        let img = WindowsImageInfo(path: "/tmp/Win11_ARM64.iso", fileName: "Win11_ARM64.iso", kind: .iso, fileSizeBytes: 6 * gib, isARM64Verified: true, magicSummary: "ISO")

        let hwM2 = HardwareSnapshot(
            modelIdentifier: "Mac14,2", serialNumber: "M2PRE1", cpuBrand: "Apple M2", architecture: "arm64",
            ramBytes: 16 * gib, macOSVersion: "15.4", macOSBuild: "24E248",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac14,2", cpuBrand: "Apple M2"),
            sipStatus: "enabled", fileVaultEnabled: false, onACPower: true, batteryPercent: 100,
            localSnapshotsCount: 0, primaryContainer: container, wimlibPath: nil, qemuImgPath: nil
        )
        let hwM4 = HardwareSnapshot(
            modelIdentifier: "Mac16,1", serialNumber: "M4PRE1", cpuBrand: "Apple M4", architecture: "arm64",
            ramBytes: 24 * gib, macOSVersion: "15.4", macOSBuild: "24E248",
            socProfile: HardwareInspector.mapSoCProfile(modelIdentifier: "Mac16,1", cpuBrand: "Apple M4"),
            sipStatus: "enabled", fileVaultEnabled: false, onACPower: true, batteryPercent: 100,
            localSnapshotsCount: 0, primaryContainer: container, wimlibPath: nil, qemuImgPath: nil
        )
        let strayAssets = AssetInventory(
            repoRoot: "/tmp/repo", bootBinPath: "/tmp/boot.bin", bootBinValid: true, bootBinSummary: "OK",
            signedDriversDir: "/tmp/wdk-signed", signedDriverCount: 10,
            signedDriverNames: AssetInventory.expectedSignedDriverBundles, signedInfCount: 10,
            appleBtInfPresent: true, appleBtBundlePresent: true,
            strayAppleBtInfInWlanBt: true, strayAppleBtInfPath: "/tmp/wdk-signed/AppleWlanBt/AppleBt.inf",
            vulkanIcdPresent: false, bootGuardScriptPath: nil, firmwareCollectorPath: nil
        )

        var opts = InstallOptions()
        opts.bootProfile = .securityDevNV2
        opts.windowsSetupConfig.username = "Guest" // reserved!

        let checksM2 = SafetyPolicy.evaluatePreflight(hardware: hwM2, image: img, plan: plan, assets: strayAssets, options: opts)
        #expect(checksM2.first(where: { $0.id == "boot_profile" })?.severity == .warning)
        #expect(checksM2.first(where: { $0.id == "windows_account" })?.severity == .blocker)
        #expect(checksM2.first(where: { $0.id == "boot_assets" })?.severity == .warning)

        opts.windowsSetupConfig.username = "Nikita"
        let checksM4 = SafetyPolicy.evaluatePreflight(hardware: hwM4, image: img, plan: plan, assets: strayAssets, options: opts)
        #expect(checksM4.first(where: { $0.id == "boot_profile" })?.severity == .pass)
        #expect(checksM4.first(where: { $0.id == "windows_account" })?.severity == .pass)
    }

    // MARK: - 44. StubOSManager RecoveryApp Payload & M4 Mach-O CTXR Wrapping

    @Test("StubOSManager materializes RecoveryApp schema-1 install-config.json and wraps M4 t8132 payload into Mach-O 64-bit CTXR")
    func stubOSManagerRecoveryAppPayloadAndMachOCTXRWrapping() throws {
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("asiwin-rec-app-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        let rawBoot = tmp.appendingPathComponent("asiwin-t8132-boot.bin")
        var rawBytes = Data(repeating: 0x55, count: 4096)
        rawBytes.replaceSubrange(0..<8, with: Data("ASIBOOT0".utf8))
        try rawBytes.write(to: rawBoot)

        let outDir = tmp.appendingPathComponent("recovery-out", isDirectory: true)
        let res = try StubOSManager.materializeRecoveryAppPayload(
            at: outDir,
            socId: "t8132",
            bootBinSourceURL: rawBoot,
            espPartitionGuid: "EEEEEEEE-2222-3333-4444-5555555555E5",
            volumeName: "AsiWin"
        )
        #expect(fm.fileExists(atPath: res.installConfigURL.path))
        let cfgData = try Data(contentsOf: res.installConfigURL)
        let cfg = try JSONDecoder().decode(RecoveryInstallConfig.self, from: cfgData)
        #expect(cfg.schema == 1)
        #expect(cfg.bootMode == "macho")
        #expect(cfg.espUUID == "EEEEEEEE-2222-3333-4444-5555555555E5")
        #expect(cfg.stage1RelPath == "AsiWinRecovery/Payloads/stage1.macho")

        let machoURL = try #require(res.stage1MachOURL)
        let machoData = try Data(contentsOf: machoURL)
        #expect(machoData.count >= 4)
        // MH_MAGIC_64 little-endian = 0xFEEDFACF -> CF FA ED FE
        #expect(machoData[0] == 0xCF && machoData[1] == 0xFA && machoData[2] == 0xED && machoData[3] == 0xFE)
    }
}
