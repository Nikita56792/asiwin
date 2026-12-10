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

// MARK: - ASIWIN_DEPLOY.json Schema (Two-Stage Native Phase-2 WinPE Handoff)

public struct AsiWinDeployManifest: Codable, Equatable, Sendable {
    public let schemaVersion: Int
    public let createdAt: Date
    public let win11PartitionGuid: String
    public let winEspPartitionGuid: String
    public let asiWinTmpPartitionGuid: String
    public let asiWinStubPartitionGuid: String?
    public let boardModel: String           // e.g. "Mac14,2" or "Mac14,15"
    public let boardId: String              // e.g. "j413" or "j415"
    public let socId: String                // e.g. "t8112"
    public let editionIndex: Int
    public let imageFileName: String        // e.g. "install.wim" or "install.esd"
    public let imageRelativePath: String    // e.g. "AsiWinStaging/sources/install.wim"
    public let adminUser: String
    public let timezone: String             // Windows TimeZone ID, e.g. "UTC", "Russian Standard Time"
    public let ramGiB: Double               // Dynamic guest RAM (e.g. 7.3125 / 15.3125 / 23.3125 — NEVER hardcoded 8!)
    public let hostRamGiB: Int              // Host physical RAM in GiB (8 / 16 / 24)
    public let screenWidth: Int             // 2560 (J413) or 2880 (J415)
    public let screenHeight: Int            // 1664 (J413) or 1864 (J415)
    public let speakerCount: Int            // 4 (J413) or 6 (J415)
    public let winFlagsHex: String          // e.g. "0x001F07FF"
    public let bootBinName: String          // e.g. "asiwin-t8112-boot.bin"
    public let tpmtFirmwareName: String     // e.g. "tpmtfw-j413.bin" or "tpmtfw-j415.bin"
    public let wlanBoardCodename: String    // e.g. "hokkaido" or "snake"
    public let wlanAntennaSku: String       // e.g. "X0", "X2", "X3"

    public init(
        schemaVersion: Int = 2,
        createdAt: Date = Date(),
        win11PartitionGuid: String,
        winEspPartitionGuid: String,
        asiWinTmpPartitionGuid: String,
        asiWinStubPartitionGuid: String? = nil,
        boardModel: String,
        boardId: String,
        socId: String = "t8112",
        editionIndex: Int = 1,
        imageFileName: String = "install.wim",
        imageRelativePath: String = "AsiWinStaging/sources/install.wim",
        adminUser: String = "User",
        timezone: String = "UTC",
        ramGiB: Double,
        hostRamGiB: Int,
        screenWidth: Int,
        screenHeight: Int,
        speakerCount: Int,
        winFlagsHex: String = VendorFirmwareExtractor.defaultStandaloneWinFlagsHex,
        bootBinName: String = "asiwin-t8112-boot.bin",
        tpmtFirmwareName: String = "tpmtfw-j413.bin",
        wlanBoardCodename: String = "hokkaido",
        wlanAntennaSku: String = ""
    ) {
        self.schemaVersion = schemaVersion
        self.createdAt = createdAt
        self.win11PartitionGuid = Phase2DeployGenerator.normalizeGuid(win11PartitionGuid)
        self.winEspPartitionGuid = Phase2DeployGenerator.normalizeGuid(winEspPartitionGuid)
        self.asiWinTmpPartitionGuid = Phase2DeployGenerator.normalizeGuid(asiWinTmpPartitionGuid)
        self.asiWinStubPartitionGuid = asiWinStubPartitionGuid.map { Phase2DeployGenerator.normalizeGuid($0) }
        self.boardModel = boardModel
        self.boardId = boardId
        self.socId = socId
        self.editionIndex = editionIndex
        self.imageFileName = imageFileName
        self.imageRelativePath = imageRelativePath
        self.adminUser = adminUser
        self.timezone = timezone
        self.ramGiB = ramGiB
        self.hostRamGiB = hostRamGiB
        self.screenWidth = screenWidth
        self.screenHeight = screenHeight
        self.speakerCount = speakerCount
        self.winFlagsHex = winFlagsHex
        self.bootBinName = bootBinName
        self.tpmtFirmwareName = tpmtFirmwareName
        self.wlanBoardCodename = wlanBoardCodename
        self.wlanAntennaSku = wlanAntennaSku
    }
}

// MARK: - Phase-2 WinPE Deploy Script, Unattend.xml & 4-Entry BCD Generator

public enum Phase2DeployGenerator {
    public static let deployManifestFileName = "ASIWIN_DEPLOY.json"
    public static let phase2ScriptFileName = "asiwin_phase2_deploy.ps1"
    public static let phase2CmdScriptFileName = "asiwin_phase2_deploy.cmd"
    public static let unattendXmlFileName = "Unattend.xml"
    public static let startnetCmdFileName = "startnet.cmd"
    public static let phase2CompletionMarkerFileName = "ASIWIN_PHASE2_COMPLETE.json"

    /// Sentinel placeholders patched live in bash right after `diskutil addPartition` allocates real GPT UUIDs.
    public static let placeholderWin11Guid = "00000000-0000-0000-0000-000000000011"
    public static let placeholderWinEspGuid = "00000000-0000-0000-0000-0000000000E5"
    public static let placeholderStagingGuid = "00000000-0000-0000-0000-0000000000AA"
    public static let placeholderStubGuid = "00000000-0000-0000-0000-0000000000A5"

    // MARK: - GUID Helpers

    public static func normalizeGuid(_ raw: String) -> String {
        raw.trimmingCharacters(in: CharacterSet.whitespacesAndNewlines.union(CharacterSet(charactersIn: "{}")))
            .uppercased()
    }

    public static func isValidPartitionGuid(_ raw: String) -> Bool {
        let norm = normalizeGuid(raw)
        return norm.range(
            of: #"^[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$"#,
            options: .regularExpression
        ) != nil
    }

    public static func parseGptPartitionGuid(fromDiskutilInfo text: String) -> String? {
        for rawLine in text.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.hasPrefix("Disk / Partition UUID:") {
                let val = line.dropFirst("Disk / Partition UUID:".count).trimmingCharacters(in: .whitespaces)
                let norm = normalizeGuid(val)
                return isValidPartitionGuid(norm) ? norm : nil
            }
        }
        return nil
    }

    // MARK: - IANA -> Windows TimeZone Mapper

    public static func mapIANATimezoneToWindows(_ iana: String) -> String {
        let trimmed = iana.trimmingCharacters(in: .whitespacesAndNewlines)
        let table: [String: String] = [
            "UTC": "UTC",
            "Etc/UTC": "UTC",
            "Europe/Moscow": "Russian Standard Time",
            "Europe/London": "GMT Standard Time",
            "Europe/Berlin": "W. Europe Standard Time",
            "Europe/Paris": "Romance Standard Time",
            "Europe/Warsaw": "Central European Standard Time",
            "Europe/Kyiv": "FLE Standard Time",
            "Europe/Kiev": "FLE Standard Time",
            "Asia/Almaty": "West Asia Standard Time",
            "Asia/Tashkent": "West Asia Standard Time",
            "Asia/Dubai": "Arabian Standard Time",
            "Asia/Tokyo": "Tokyo Standard Time",
            "Asia/Seoul": "Korea Standard Time",
            "Asia/Shanghai": "China Standard Time",
            "Asia/Singapore": "Singapore Standard Time",
            "Asia/Kolkata": "India Standard Time",
            "America/Los_Angeles": "Pacific Standard Time",
            "America/Denver": "Mountain Standard Time",
            "America/Chicago": "Central Standard Time",
            "America/New_York": "Eastern Standard Time",
            "America/Toronto": "Eastern Standard Time",
            "Australia/Sydney": "AUS Eastern Standard Time"
        ]
        if let mapped = table[trimmed] {
            return mapped
        }
        // If caller already provided a Windows timezone ID (e.g. "Pacific Standard Time"), pass through cleanly
        if trimmed.hasSuffix("Standard Time") || trimmed == "UTC" {
            return trimmed
        }
        return "UTC"
    }

    // MARK: - Build & Serialize ASIWIN_DEPLOY.json

    public static func makeDeployManifest(
        hardware: HardwareSnapshot?,
        image: WindowsImageInfo?,
        options: InstallOptions,
        win11PartitionGuid: String = placeholderWin11Guid,
        winEspPartitionGuid: String = placeholderWinEspGuid,
        asiWinTmpPartitionGuid: String = placeholderStagingGuid,
        asiWinStubPartitionGuid: String? = placeholderStubGuid,
        identity: IODeviceTreeIdentity? = nil
    ) -> AsiWinDeployManifest {
        let board = hardware?.boardProfile ?? HardwareInspector.resolveBoardProfile(
            modelIdentifier: hardware?.modelIdentifier ?? "Mac14,2"
        )
        let hostBytes = hardware?.ramBytes ?? (16 * SafetyPolicy.gibBytes)
        let budget = hardware?.guestRAMBudget ?? HardwareInspector.computeGuestRAMBudget(
            hostRAMBytes: hostBytes,
            boardProfile: board,
            isStandalone: true
        )

        let imageFileName: String
        let imageRelPath: String
        if let img = image {
            switch img.kind {
            case .esd:
                imageFileName = "install.esd"
                imageRelPath = "AsiWinStaging/sources/install.esd"
            case .wim:
                imageFileName = "install.wim"
                imageRelPath = "AsiWinStaging/sources/install.wim"
            case .iso:
                imageFileName = "install.wim"
                imageRelPath = "AsiWinStaging/sources/install.wim"
            case .qcow2, .rawImg, .unknown:
                imageFileName = img.fileName
                imageRelPath = "AsiWinStaging/\(img.fileName)"
            }
        } else {
            imageFileName = "install.wim"
            imageRelPath = "AsiWinStaging/sources/install.wim"
        }

        let safeUser = sanitizeAdminUsername(options.adminUser)
        let winTz = mapIANATimezoneToWindows(options.timezone)

        return AsiWinDeployManifest(
            schemaVersion: 2,
            createdAt: Date(),
            win11PartitionGuid: win11PartitionGuid,
            winEspPartitionGuid: winEspPartitionGuid,
            asiWinTmpPartitionGuid: asiWinTmpPartitionGuid,
            asiWinStubPartitionGuid: asiWinStubPartitionGuid,
            boardModel: board.modelIdentifier,
            boardId: board.boardId,
            socId: hardware?.socProfile.socId ?? "t8112",
            editionIndex: max(1, options.selectedWimIndex),
            imageFileName: imageFileName,
            imageRelativePath: imageRelPath,
            adminUser: safeUser,
            timezone: winTz,
            ramGiB: budget.guestRAMGiB,
            hostRamGiB: budget.hostRAMGiB,
            screenWidth: board.screenWidth,
            screenHeight: board.screenHeight,
            speakerCount: board.speakerCount,
            winFlagsHex: options.standaloneWinFlagsHex,
            bootBinName: hardware?.socProfile.bootBinName ?? StubOSManager.bootBinName(forSocId: hardware?.socProfile.socId),
            tpmtFirmwareName: board.tpmtFirmwareName,
            wlanBoardCodename: identity?.wlanBoardCodename ?? board.defaultWlanBoardCodename,
            wlanAntennaSku: identity?.antennaSku ?? ""
        )
    }

    public static func renderDeployManifestJSON(_ manifest: AsiWinDeployManifest) throws -> String {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        encoder.dateEncodingStrategy = .iso8601
        let data = try encoder.encode(manifest)
        guard let text = String(data: data, encoding: .utf8) else {
            throw NSError(domain: "AsiWinDeploy", code: 1, userInfo: [NSLocalizedDescriptionKey: "UTF-8 encode failed"])
        }
        return text + "\n"
    }

    public static func decodeDeployManifest(from data: Data) throws -> AsiWinDeployManifest {
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        return try decoder.decode(AsiWinDeployManifest.self, from: data)
    }

    private static func sanitizeAdminUsername(_ raw: String) -> String {
        let allowed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            .filter { $0.isLetter || $0.isNumber || $0 == "_" || $0 == "-" }
        let clipped = String(allowed.prefix(20))
        return clipped.isEmpty ? "User" : clipped
    }

    private static func xmlEscape(_ raw: String) -> String {
        raw.replacingOccurrences(of: "&", with: "&amp;")
            .replacingOccurrences(of: "<", with: "&lt;")
            .replacingOccurrences(of: ">", with: "&gt;")
            .replacingOccurrences(of: "\"", with: "&quot;")
            .replacingOccurrences(of: "'", with: "&apos;")
    }

    // MARK: - Unattend.xml (FinishSetup / OOBE Bypass / Local Admin / Timezone)

    public static func renderUnattendXml(manifest: AsiWinDeployManifest) -> String {
        let user = xmlEscape(sanitizeAdminUsername(manifest.adminUser))
        let tz = xmlEscape(manifest.timezone)
        let model = xmlEscape(manifest.boardModel)
        let width = manifest.screenWidth
        let height = manifest.screenHeight

        return """
        <?xml version="1.0" encoding="utf-8"?>
        <unattend xmlns="urn:schemas-microsoft-com:unattend">
          <settings pass="specialize">
            <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
              <ComputerName>ASIWIN-\(manifest.boardId.uppercased())</ComputerName>
              <TimeZone>\(tz)</TimeZone>
              <OEMInformation>
                <Manufacturer>Apple Silicon (AsiWin)</Manufacturer>
                <Model>\(model) (\(width)x\(height))</Model>
              </OEMInformation>
            </component>
            <component name="Microsoft-Windows-Deployment" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
              <RunSynchronous>
                <RunSynchronousCommand wcm:action="add">
                  <Order>1</Order>
                  <Path>reg add HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\OOBE /v BypassNRO /t REG_DWORD /d 1 /f</Path>
                  <Description>Bypass OOBE online account requirement</Description>
                </RunSynchronousCommand>
              </RunSynchronous>
            </component>
          </settings>
          <settings pass="oobeSystem">
            <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
              <OOBE>
                <HideEULAPage>true</HideEULAPage>
                <HideLocalAccountScreen>true</HideLocalAccountScreen>
                <HideOEMRegistrationScreen>true</HideOEMRegistrationScreen>
                <HideOnlineAccountScreens>true</HideOnlineAccountScreens>
                <HideWirelessSetupInOOBE>true</HideWirelessSetupInOOBE>
                <ProtectYourPC>3</ProtectYourPC>
                <SkipMachineOOBE>true</SkipMachineOOBE>
                <SkipUserOOBE>true</SkipUserOOBE>
              </OOBE>
              <UserAccounts>
                <LocalAccounts>
                  <LocalAccount wcm:action="add">
                    <Name>\(user)</Name>
                    <DisplayName>\(user)</DisplayName>
                    <Group>Administrators</Group>
                    <Password>
                      <Value></Value>
                      <PlainText>true</PlainText>
                    </Password>
                  </LocalAccount>
                </LocalAccounts>
              </UserAccounts>
              <AutoLogon>
                <Enabled>true</Enabled>
                <LogonCount>1</LogonCount>
                <Username>\(user)</Username>
                <Password>
                  <Value></Value>
                  <PlainText>true</PlainText>
                </Password>
              </AutoLogon>
              <FirstLogonCommands>
                <SynchronousCommand wcm:action="add">
                  <Order>1</Order>
                  <CommandLine>powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\\AsiWin\\asiwin_firstboot_complete.ps1</CommandLine>
                  <Description>Signal Windows 11 completion for macOS ASIWIN_TMP auto-reclaim</Description>
                </SynchronousCommand>
                <SynchronousCommand wcm:action="add">
                  <Order>2</Order>
                  <CommandLine>powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\\AsiWin\\harden_windows_update.ps1</CommandLine>
                  <Description>Install AsiWinBootGuard Windows Update protection</Description>
                </SynchronousCommand>
                <SynchronousCommand wcm:action="add">
                  <Order>3</Order>
                  <CommandLine>cmd.exe /c if exist C:\\AsiWin\\AppleMediaMft.dll regsvr32.exe /s C:\\AsiWin\\AppleMediaMft.dll</CommandLine>
                  <Description>Register AppleMediaMft.dll Media Foundation COM MFT (DCH)</Description>
                </SynchronousCommand>
              </FirstLogonCommands>
            </component>
          </settings>
        </unattend>
        """
    }

    // MARK: - Unattended Phase-2 WinPE Deployment Script (asiwin_phase2_deploy.ps1)

    public static func renderPhase2WinPEDeployScript(manifest: AsiWinDeployManifest) -> String {
        let spbcdPatcherFn = SpecializeXmlPatcher.renderWinPEPowerShellPatcher()
        return """
        #Requires -Version 5.1
        <#
        .SYNOPSIS
            AsiWin Universal Phase-2 WinPE Unattended Native 4Kn NTFS Installer
            Target: \(manifest.boardModel) (\(manifest.boardId.uppercased()), \(manifest.screenWidth)x\(manifest.screenHeight), \(manifest.speakerCount) speakers, \(String(format: "%.2f", manifest.ramGiB)) GiB guest RAM)
        #>
        $ErrorActionPreference = "Stop"

        function Write-Step([string]$Msg) {
            Write-Host "[AsiWin-Phase2] $Msg" -ForegroundColor Cyan
        }

        function Normalize-Guid([string]$Raw) {
            if (-not $Raw) { return "" }
            return ($Raw.Trim().Trim('{', '}').ToUpperInvariant())
        }

        \(spbcdPatcherFn)

        # ---------------------------------------------------------------------------
        # 1. Locate ASIWIN_TMP & Load ASIWIN_DEPLOY.json
        # ---------------------------------------------------------------------------
        Write-Step "Locating ASIWIN_TMP staging volume and \(deployManifestFileName)..."
        $stagingVol = Get-Volume | Where-Object { $_.FileSystemLabel -eq 'ASIWIN_TMP' } | Select-Object -First 1
        if (-not $stagingVol -or -not $stagingVol.DriveLetter) {
            throw "FATAL: Could not locate ExFAT staging partition ASIWIN_TMP."
        }
        $stageDrive = "$($stagingVol.DriveLetter):"
        $manifestPath = Join-Path $stageDrive "\(deployManifestFileName)"
        if (-not (Test-Path -LiteralPath $manifestPath)) {
            throw "FATAL: Missing $manifestPath on ASIWIN_TMP."
        }
        $cfg = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
        $expectedWin11Guid = Normalize-Guid $cfg.win11PartitionGuid
        $expectedWinEspGuid = Normalize-Guid $cfg.winEspPartitionGuid
        $expectedTmpGuid = Normalize-Guid $cfg.asiWinTmpPartitionGuid
        $expectedStubGuid = Normalize-Guid $cfg.asiWinStubPartitionGuid

        if (-not $expectedWin11Guid -or -not $expectedWinEspGuid) {
            throw "FATAL: ASIWIN_DEPLOY.json is missing required GPT Unique Partition GUIDs."
        }
        Write-Step "Manifest OK: board=$($cfg.boardModel) ($($cfg.boardId)) edition=$($cfg.editionIndex) RAM=$($cfg.ramGiB)GiB"
        Write-Step "Expected WIN11 GPT GUID : $expectedWin11Guid"
        Write-Step "Expected WINESP GPT GUID: $expectedWinEspGuid"

        # ---------------------------------------------------------------------------
        # 2. STRICT GPT Unique Partition GUID Verification BEFORE ANY FORMAT!
        # ---------------------------------------------------------------------------
        $allParts = Get-Partition
        $win11Part = $allParts | Where-Object { (Normalize-Guid $_.Guid) -eq $expectedWin11Guid } | Select-Object -First 1
        $winEspPart = $allParts | Where-Object { (Normalize-Guid $_.Guid) -eq $expectedWinEspGuid } | Select-Object -First 1
        $tmpPart = $allParts | Where-Object { (Normalize-Guid $_.Guid) -eq $expectedTmpGuid } | Select-Object -First 1

        if (-not $win11Part) {
            throw "SAFETY ABORT: No partition on internal NVMe matches WIN11 GPT Unique Partition GUID $expectedWin11Guid! Refusing to format."
        }
        if (-not $winEspPart) {
            throw "SAFETY ABORT: No partition on internal NVMe matches WINESP GPT Unique Partition GUID $expectedWinEspGuid!"
        }
        # Never format Apple APFS, EFI System Partition, ASIWIN_TMP, or AsiWin Stub OS!
        $win11TypeGuid = Normalize-Guid $win11Part.GptType
        if ($win11TypeGuid -eq '7C3457EF-0000-11AA-AA11-00306543ECAC' -or
            $win11TypeGuid -eq 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B' -or
            (Normalize-Guid $win11Part.Guid) -eq $expectedTmpGuid -or
            ($expectedStubGuid -and (Normalize-Guid $win11Part.Guid) -eq $expectedStubGuid)) {
            throw "SAFETY ABORT: Matched WIN11 partition has protected GPT type ($win11TypeGuid) or protected GUID!"
        }

        Write-Step "Verified WIN11 partition: Disk $($win11Part.DiskNumber) Partition $($win11Part.PartitionNumber) GUID=$($win11Part.Guid)"
        Write-Step "Verified WINESP partition: Disk $($winEspPart.DiskNumber) Partition $($winEspPart.PartitionNumber) GUID=$($winEspPart.Guid)"

        # Assign deterministic drive letters W: (WIN11) and S: (WINESP) and format WIN11 to Native 4Kn NTFS (/A:4096)
        $dpScript = @"
        select disk $($win11Part.DiskNumber)
        select partition $($win11Part.PartitionNumber)
        format fs=ntfs quick unit=4096 label="WIN11"
        assign letter=W
        select disk $($winEspPart.DiskNumber)
        select partition $($winEspPart.PartitionNumber)
        assign letter=S
        exit
        "@
        $dpPath = "X:\\asiwin_format_win11.txt"
        Set-Content -Path $dpPath -Value $dpScript -Encoding ASCII
        Write-Step "Formatting GUID-verified WIN11 partition to native 4Kn NTFS (unit=4096 /A:4096)..."
        & diskpart.exe /s $dpPath
        if ($LASTEXITCODE -ne 0) { throw "diskpart format fs=ntfs quick unit=4096 failed (rc=$LASTEXITCODE)." }

        # ---------------------------------------------------------------------------
        # 3. Apply Windows 11 ARM64 Image (install.wim or install.esd) via DISM
        # ---------------------------------------------------------------------------
        $stageRoot = Join-Path $stageDrive "AsiWinStaging"
        $imagePath = Join-Path $stageDrive ($cfg.imageRelativePath -replace '/', '\\')
        if (-not (Test-Path -LiteralPath $imagePath)) {
            $wimFallback = Join-Path $stageRoot "sources\\install.wim"
            $esdFallback = Join-Path $stageRoot "sources\\install.esd"
            if (Test-Path -LiteralPath $wimFallback) { $imagePath = $wimFallback }
            elseif (Test-Path -LiteralPath $esdFallback) { $imagePath = $esdFallback }
            else { throw "FATAL: Neither install.wim nor install.esd found under $stageRoot\\sources." }
        }
        Write-Step "Applying Windows 11 ARM64 image ($imagePath, Index=$($cfg.editionIndex)) to W:\\ ..."
        & dism.exe /Apply-Image /ImageFile:"$imagePath" /Index:$($cfg.editionIndex) /ApplyDir:W:\\
        if ($LASTEXITCODE -ne 0) { throw "dism /Apply-Image failed (rc=$LASTEXITCODE)." }

        # ---------------------------------------------------------------------------
        # 4. Dynamic Specialize.xml (SpBcd) Patch — Works on Any Win11 Build
        # ---------------------------------------------------------------------------
        $specializeXml = "W:\\Windows\\System32\\Sysprep\\ActionFiles\\Specialize.xml"
        Write-Step "Dynamically patching SpBcd out of $specializeXml ..."
        [void](Invoke-AsiWinPatchSpecializeXml -Path $specializeXml)

        # ---------------------------------------------------------------------------
        # 5. Inject Signed Apple Silicon WDK Drivers (10 bundles: AppleAgx/Ane/Ans/Audio/Bt/Camera/Input/Media+MFT/Power/WlanBt)
        #    + Optional AppleAgxWddm + Borealis UMDs + Single-Entry Khronos Vulkan ICD Registry Registration
        # ---------------------------------------------------------------------------
        $driversDir = Join-Path $stageRoot "Drivers"
        $swHive = "W:\\Windows\\System32\\config\\SOFTWARE"
        New-Item -ItemType Directory -Path "W:\\AsiWin" -Force | Out-Null
        if (Test-Path -LiteralPath $driversDir) {
            $certPath = Join-Path $driversDir "AsiWinTestCert.cer"
            if ((Test-Path -LiteralPath $certPath) -and (Test-Path -LiteralPath $swHive)) {
                Write-Step "Injecting AsiWinTestCert.cer into offline ROOT and TrustedPublisher trust stores..."
                $cert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($certPath)
                $thumb = $cert.Thumbprint.ToUpperInvariant()
                $rawDer = $cert.RawData
                $ms = New-Object System.IO.MemoryStream
                $bw = New-Object System.IO.BinaryWriter($ms)
                $bw.Write([UInt32]0x00000020)
                $bw.Write([UInt32]0x00000001)
                $bw.Write([UInt32]$rawDer.Length)
                $bw.Write($rawDer)
                $bw.Flush()
                $blobBytes = $ms.ToArray()
                $bw.Dispose()
                $ms.Dispose()
                $hiveKey = "HKLM\\ASIWIN_OFFLINE_SW"
                $hiveLoaded = $false
                try {
                    & reg.exe load $hiveKey $swHive | Out-Null
                    if ($LASTEXITCODE -eq 0) {
                        $hiveLoaded = $true
                        foreach ($store in @("ROOT", "TrustedPublisher")) {
                            $regPath = "Registry::$hiveKey\\Microsoft\\SystemCertificates\\$store\\Certificates\\$thumb"
                            New-Item -Path $regPath -Force | Out-Null
                            Set-ItemProperty -Path $regPath -Name "Blob" -Value $blobBytes -Type Binary
                        }
                    }
                } finally {
                    if ($hiveLoaded) {
                        for ($a = 1; $a -le 6; $a++) {
                            [GC]::Collect()
                            [GC]::WaitForPendingFinalizers()
                            Start-Sleep -Milliseconds (200 * $a)
                            & reg.exe unload $hiveKey 2>&1 | Out-Null
                            if ($LASTEXITCODE -eq 0) { break }
                        }
                    }
                }
            }
            Write-Step "Injecting 10 signed Apple Silicon ARM64 driver bundles via DISM (/Recurse covers AppleBt\\AppleBt.inf, AppleMedia\\AppleMedia.inf, AppleAne\\AppleAne.inf)..."
            & dism.exe /Image:W:\\ /Add-Driver /Driver:"$driversDir" /Recurse /ForceUnsigned
            if ($LASTEXITCODE -ne 0) { throw "dism /Add-Driver failed (rc=$LASTEXITCODE)." }

            # Stage AppleMediaMft.dll for FirstLogon regsvr32 /s Media Foundation COM registration
            $mftDllSrc = Join-Path $driversDir "AppleMedia\\AppleMediaMft.dll"
            if (Test-Path -LiteralPath $mftDllSrc) {
                Write-Step "Staging AppleMediaMft.dll -> W:\\AsiWin\\AppleMediaMft.dll (registered via regsvr32 /s at FirstLogon)..."
                Copy-Item -LiteralPath $mftDllSrc -Destination "W:\\AsiWin\\AppleMediaMft.dll" -Force
            }
        }

        # Optional Borealis WDDM 3D driver (`AppleAgxWddm`)
        $wddmDir = Join-Path $stageRoot "AppleAgxWddm"
        if (-not (Test-Path -LiteralPath $wddmDir)) {
            $wddmDir = Join-Path $driversDir "AppleAgxWddm"
        }
        if ((Test-Path -LiteralPath $wddmDir) -and (Test-Path -LiteralPath (Join-Path $wddmDir "AppleAgxWddm.inf"))) {
            Write-Step "Injecting optional Borealis WDDM 3D driver (AppleAgxWddm.inf) via DISM..."
            & dism.exe /Image:W:\\ /Add-Driver /Driver:"$wddmDir" /ForceUnsigned
            if ($LASTEXITCODE -ne 0) { Write-Warning "Optional AppleAgxWddm DISM injection returned rc=$LASTEXITCODE" }
        }

        # Stage Borealis UMDs (`AuroraD3D11Triton.dll`, `AuroraD3D12*.dll`, `vulkan_asahi.dll`, `dxvk_*.dll`, `asahi_d3dkmt_icd.json`)
        # and/or legacy `AppleAgxVkIcd.dll`, then register STRICTLY ONE Khronos Vulkan ICD entry in offline SOFTWARE hive!
        $activeVulkanIcdJsonPath = $null
        $borealisDir = Join-Path $stageRoot "BorealisUMD"
        if (-not (Test-Path -LiteralPath $borealisDir)) {
            $borealisDir = Join-Path $driversDir "BorealisUMD"
        }
        if (Test-Path -LiteralPath $borealisDir) {
            Write-Step "Staging Borealis UMDs (AuroraD3D11Triton / AuroraD3D12 / vulkan_asahi / DXVK / asahi_d3dkmt_icd.json)..."
            New-Item -ItemType Directory -Path "W:\\AsiWin\\BorealisUMD" -Force | Out-Null
            $umdPatterns = @("AuroraD3D11Triton.dll", "AuroraD3D12*.dll", "vulkan_asahi.dll", "dxvk_*.dll", "asahi_d3dkmt_icd.json")
            foreach ($pat in $umdPatterns) {
                Get-ChildItem -Path $borealisDir -Filter $pat -File -ErrorAction SilentlyContinue | ForEach-Object {
                    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path "W:\\Windows\\System32" $_.Name) -Force
                    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path "W:\\AsiWin\\BorealisUMD" $_.Name) -Force
                }
            }
            if ((Test-Path -LiteralPath "W:\\Windows\\System32\\vulkan_asahi.dll") -and (Test-Path -LiteralPath "W:\\Windows\\System32\\asahi_d3dkmt_icd.json")) {
                $activeVulkanIcdJsonPath = "C:\\Windows\\System32\\asahi_d3dkmt_icd.json"
            }
        }

        $vkDir = Join-Path $stageRoot "VulkanICD"
        if (Test-Path -LiteralPath $vkDir) {
            $vkDll = Join-Path $vkDir "AppleAgxVkIcd.dll"
            if (Test-Path -LiteralPath $vkDll) {
                Write-Step "Staging AppleAgx Vulkan ICD -> W:\\Windows\\System32\\AppleAgxVkIcd.dll..."
                Copy-Item -LiteralPath $vkDll -Destination "W:\\Windows\\System32\\AppleAgxVkIcd.dll" -Force
            }
            $vkJson = Join-Path $vkDir "apple_agx_icd.json"
            if (Test-Path -LiteralPath $vkJson) {
                Copy-Item -LiteralPath $vkJson -Destination "W:\\Windows\\System32\\apple_agx_icd.json" -Force
                if (-not $activeVulkanIcdJsonPath) {
                    $activeVulkanIcdJsonPath = "C:\\Windows\\System32\\apple_agx_icd.json"
                }
            }
        }

        if ($activeVulkanIcdJsonPath -and (Test-Path -LiteralPath $swHive)) {
            Write-Step "Registering single-entry Khronos Vulkan ICD in offline SOFTWARE hive: $activeVulkanIcdJsonPath ..."
            $vkHiveKey = "HKLM\\ASIWIN_OFFLINE_VK"
            $vkHiveLoaded = $false
            try {
                & reg.exe load $vkHiveKey $swHive | Out-Null
                if ($LASTEXITCODE -eq 0) {
                    $vkHiveLoaded = $true
                    $vkDriversReg = "Registry::$vkHiveKey\\Khronos\\Vulkan\\Drivers"
                    New-Item -Path $vkDriversReg -Force | Out-Null
                    # Single-entry Khronos Vulkan ICD invariant: remove competing ICD registrations before writing active ICD
                    foreach ($staleIcd in @("C:\\Windows\\System32\\asahi_d3dkmt_icd.json", "C:\\Windows\\System32\\apple_agx_icd.json")) {
                        Remove-ItemProperty -Path $vkDriversReg -Name $staleIcd -ErrorAction SilentlyContinue
                    }
                    New-ItemProperty -Path $vkDriversReg -Name $activeVulkanIcdJsonPath -Value 0 -PropertyType DWord -Force | Out-Null
                }
            } finally {
                if ($vkHiveLoaded) {
                    for ($a = 1; $a -le 6; $a++) {
                        [GC]::Collect()
                        [GC]::WaitForPendingFinalizers()
                        Start-Sleep -Milliseconds (200 * $a)
                        & reg.exe unload $vkHiveKey 2>&1 | Out-Null
                        if ($LASTEXITCODE -eq 0) { break }
                    }
                }
            }
        }

        # ---------------------------------------------------------------------------
        # 6. Copy Local Host-Extracted vendorfw (Wi-Fi / BT / MTP / ISP)
        # ---------------------------------------------------------------------------
        $fwDir = Join-Path $stageRoot "Firmware"
        if (Test-Path -LiteralPath $fwDir) {
            Write-Step "Copying local vendorfw (brcm + AppleFirmware) into W:\\Windows\\System32\\drivers..."
            $brcmSrc = Join-Path $fwDir "brcm"
            $appleFwSrc = Join-Path $fwDir "AppleFirmware"
            if (Test-Path -LiteralPath $brcmSrc) {
                New-Item -ItemType Directory -Path "W:\\Windows\\System32\\drivers\\brcm" -Force | Out-Null
                Copy-Item -Path (Join-Path $brcmSrc "*") -Destination "W:\\Windows\\System32\\drivers\\brcm" -Recurse -Force
                New-Item -ItemType Directory -Path "W:\\Windows\\System32\\drivers\\AppleWlanBt\\firmware\\brcm" -Force | Out-Null
                Copy-Item -Path (Join-Path $brcmSrc "*") -Destination "W:\\Windows\\System32\\drivers\\AppleWlanBt\\firmware\\brcm" -Recurse -Force
            }
            if (Test-Path -LiteralPath $appleFwSrc) {
                New-Item -ItemType Directory -Path "W:\\Windows\\System32\\drivers\\AppleFirmware" -Force | Out-Null
                Copy-Item -Path (Join-Path $appleFwSrc "*") -Destination "W:\\Windows\\System32\\drivers\\AppleFirmware" -Recurse -Force
                $ispDirDst = "W:\\Windows\\System32\\drivers\\AppleFirmware\\isp"
                $j413Set = Join-Path $ispDirDst "isp-setfile-j413.bin"
                $j415Set = Join-Path $ispDirDst "isp-setfile-j415.bin"
                if ((-not (Test-Path -LiteralPath $j413Set)) -and (Test-Path -LiteralPath $j415Set)) {
                    Copy-Item -LiteralPath $j415Set -Destination $j413Set -Force
                }
            }
            New-Item -ItemType Directory -Path "W:\\AsiWin\\Firmware" -Force | Out-Null
            Copy-Item -Path (Join-Path $fwDir "*") -Destination "W:\\AsiWin\\Firmware" -Recurse -Force
        }

        # ---------------------------------------------------------------------------
        # 7. Configure FinishSetup / Unattend.xml + AsiWinBootGuard + Reclaim Marker Script
        # ---------------------------------------------------------------------------
        Write-Step "Configuring FinishSetup / Unattend.xml and AsiWinBootGuard..."
        New-Item -ItemType Directory -Path "W:\\Windows\\Panther" -Force | Out-Null
        New-Item -ItemType Directory -Path "W:\\AsiWin" -Force | Out-Null
        $unattendSrc = Join-Path $stageRoot "\(unattendXmlFileName)"
        if (Test-Path -LiteralPath $unattendSrc) {
            Copy-Item -LiteralPath $unattendSrc -Destination "W:\\Windows\\Panther\\Unattend.xml" -Force
        }
        $bootGuardSrc = Join-Path $stageRoot "harden_windows_update.ps1"
        if (Test-Path -LiteralPath $bootGuardSrc) {
            Copy-Item -LiteralPath $bootGuardSrc -Destination "W:\\AsiWin\\harden_windows_update.ps1" -Force
        }
        $firstBootSrc = Join-Path $stageDrive "\(StagingReclaimManager.firstBootScriptFileName)"
        if (Test-Path -LiteralPath $firstBootSrc) {
            Copy-Item -LiteralPath $firstBootSrc -Destination "W:\\AsiWin\\\(StagingReclaimManager.firstBootScriptFileName)" -Force
        }
        $agentSrc = Join-Path $stageRoot "Drivers\\AsiWinAgent\\AsiWinAgent.exe"
        if (Test-Path -LiteralPath $agentSrc) {
            Copy-Item -LiteralPath $agentSrc -Destination "W:\\AsiWin\\AsiWinAgent.exe" -Force
        }
        $diagSrc = Join-Path $stageRoot "Tools\\asiwin_diag.exe"
        if (-not (Test-Path -LiteralPath $diagSrc)) {
            $diagSrc = Join-Path $stageRoot "Drivers\\asiwin_diag.exe"
        }
        if (Test-Path -LiteralPath $diagSrc) {
            Copy-Item -LiteralPath $diagSrc -Destination "W:\\AsiWin\\asiwin_diag.exe" -Force
        }
        $bootWinSrc = Join-Path $stageRoot $cfg.bootBinName
        if (Test-Path -LiteralPath $bootWinSrc) {
            Copy-Item -LiteralPath $bootWinSrc -Destination (Join-Path "W:\\AsiWin" $cfg.bootBinName) -Force
        }

        # ---------------------------------------------------------------------------
        # 8. Build 4-Entry Battle-Ready UEFI BCD on WINESP (Golden + Safe Mode + Rescue WinPE + Sandbox)
        # ---------------------------------------------------------------------------
        Write-Step "Creating 4-entry UEFI BCD on WINESP (S:\\EFI\\Microsoft\\Boot\\BCD)..."
        & bcdboot.exe W:\\Windows /s S: /f UEFI
        if ($LASTEXITCODE -ne 0) { throw "bcdboot failed (rc=$LASTEXITCODE)." }

        $bcdStore = "S:\\EFI\\Microsoft\\Boot\\BCD"
        # Entry 1: Golden {default}
        & bcdedit.exe /store $bcdStore /set "{default}" description "Windows 11 ARM64 (AsiWin Golden)"
        & bcdedit.exe /store $bcdStore /set "{default}" hypervisorlaunchtype off
        & bcdedit.exe /store $bcdStore /set "{default}" testsigning on
        & bcdedit.exe /store $bcdStore /set "{default}" nointegritychecks on
        & bcdedit.exe /store $bcdStore /set "{default}" recoveryenabled no
        & bcdedit.exe /store $bcdStore /set "{default}" bootmenupolicy Standard
        & bcdedit.exe /store $bcdStore /set "{bootmgr}" timeout 5

        # Mirror ASIBOOT0 payload to S:\\m1n1\\boot.bin for cable-free m1n1-dev chainloading (<ESP_UUID>;m1n1/boot.bin)
        $bootStageSrc = Join-Path $stageRoot $cfg.bootBinName
        if (Test-Path -LiteralPath $bootStageSrc) {
            New-Item -ItemType Directory -Path "S:\\m1n1" -Force | Out-Null
            Copy-Item -LiteralPath $bootStageSrc -Destination "S:\\m1n1\\boot.bin" -Force
        }

        # Entry 2: Safe Mode + EMS {asiwin-safe}
        $safeCopyOut = (& bcdedit.exe /store $bcdStore /copy "{default}" /d "Windows 11 ARM64 (AsiWin Safe Mode + EMS)") -join "`n"
        if ($safeCopyOut -match '(\\{[0-9a-fA-F-]+\\})') {
            $safeGuid = $Matches[1]
            & bcdedit.exe /store $bcdStore /set $safeGuid safeboot minimal
            & bcdedit.exe /store $bcdStore /set $safeGuid ems on
        }

        # Entry 3: Rescue WinPE {asiwin-rescue} (ramdisk S:\\sources\\rescue.wim)
        $rescueWim = "S:\\sources\\rescue.wim"
        if (-not (Test-Path -LiteralPath $rescueWim) -and (Test-Path -LiteralPath "S:\\sources\\boot.wim")) {
            Copy-Item -LiteralPath "S:\\sources\\boot.wim" -Destination $rescueWim -Force
        }
        & bcdedit.exe /store $bcdStore /create "{ramdiskoptions}" /d "AsiWin Ramdisk Options" | Out-Null
        & bcdedit.exe /store $bcdStore /set "{ramdiskoptions}" ramdisksdidevice partition=S:
        & bcdedit.exe /store $bcdStore /set "{ramdiskoptions}" ramdisksdipath "\\EFI\\Microsoft\\Boot\\boot.sdi"
        $rescueOut = (& bcdedit.exe /store $bcdStore /create /application osloader /d "AsiWin Rescue WinPE") -join "`n"
        if ($rescueOut -match '(\\{[0-9a-fA-F-]+\\})') {
            $rescueGuid = $Matches[1]
            & bcdedit.exe /store $bcdStore /set $rescueGuid device "ramdisk=[S:]\\sources\\rescue.wim,{ramdiskoptions}"
            & bcdedit.exe /store $bcdStore /set $rescueGuid osdevice "ramdisk=[S:]\\sources\\rescue.wim,{ramdiskoptions}"
            & bcdedit.exe /store $bcdStore /set $rescueGuid path "\\Windows\\System32\\winload.efi"
            & bcdedit.exe /store $bcdStore /set $rescueGuid systemroot "\\Windows"
            & bcdedit.exe /store $bcdStore /set $rescueGuid winpe yes
            & bcdedit.exe /store $bcdStore /set $rescueGuid detecthal yes
            & bcdedit.exe /store $bcdStore /displayorder $rescueGuid /addlast
        }

        # Entry 4: Diagnostics / 1-Shot Kernel Debug Entry {asiwin-diag}
        $diagOut = (& bcdedit.exe /store $bcdStore /copy "{default}" /d "Windows 11 ARM64 (AsiWin Diagnostics + EMS)") -join "`n"
        if ($diagOut -match '(\\{[0-9a-fA-F-]+\\})') {
            $diagGuid = $Matches[1]
            & bcdedit.exe /store $bcdStore /set $diagGuid ems on
            & bcdedit.exe /store $bcdStore /set $diagGuid bootlog yes
            & bcdedit.exe /store $bcdStore /set $diagGuid sos on
        }

        # ---------------------------------------------------------------------------
        # 9. Verify 4Kn NTFS Volume Cleanliness (chkdsk /f /x + Dirty-Bit Query)
        # ---------------------------------------------------------------------------
        Write-Step "Running chkdsk W: /f /x and verifying NTFS dirty bit is clear..."
        & chkdsk.exe W: /f /x
        if ($LASTEXITCODE -ne 0) { throw "chkdsk W: /f /x reported filesystem errors (rc=$LASTEXITCODE)." }
        $dirtyOut = (& fsutil.exe dirty query W:) -join " "
        Write-Step "fsutil dirty query W: -> $dirtyOut"
        if ($dirtyOut -notmatch "NOT Dirty") {
            throw "FATAL: WIN11 NTFS volume W: still has dirty bit set after chkdsk!"
        }

        # ---------------------------------------------------------------------------
        # 10. Write Phase-2 Completion Marker & Reboot Cleanly Straight to Desktop
        # ---------------------------------------------------------------------------
        $phase2Marker = @{
            schemaVersion = 2
            completedAtUTC = (Get-Date).ToUniversalTime().ToString("o")
            win11PartitionGuid = $expectedWin11Guid
            winEspPartitionGuid = $expectedWinEspGuid
            asiWinTmpPartitionGuid = $expectedTmpGuid
            boardModel = $cfg.boardModel
            status = "phase2_deployed"
        } | ConvertTo-Json -Depth 3
        Set-Content -Path (Join-Path $stageDrive "\(phase2CompletionMarkerFileName)") -Value $phase2Marker -Encoding UTF8
        New-Item -ItemType Directory -Path "S:\\EFI\\ASIWIN" -Force | Out-Null
        Set-Content -Path "S:\\EFI\\ASIWIN\\phase2_complete.flag" -Value $phase2Marker -Encoding UTF8

        Write-Step "Phase-2 deployment COMPLETE! Rebooting cleanly into Windows 11 ARM64 Desktop..."
        & wpeutil.exe reboot
        """
    }

    // MARK: - Pure-WinPE Native CMD Phase-2 Deployer (asiwin_phase2_deploy.cmd — ZERO PowerShell!)

    private static func sanitizeCmdValue(_ raw: String) -> String {
        let forbidden: Set<Character> = ["&", "|", "<", ">", "%", "!", "^", "\"", "\r", "\n", "(", ")"]
        return String(raw.filter { $0.isASCII && !forbidden.contains($0) })
    }

    public static func renderPhase2WinPEDeployCmd(manifest: AsiWinDeployManifest) -> String {
        let win11Guid = sanitizeCmdValue(normalizeGuid(manifest.win11PartitionGuid))
        let winEspGuid = sanitizeCmdValue(normalizeGuid(manifest.winEspPartitionGuid))
        let tmpGuid = sanitizeCmdValue(normalizeGuid(manifest.asiWinTmpPartitionGuid))
        let stubGuid = sanitizeCmdValue(manifest.asiWinStubPartitionGuid.map { normalizeGuid($0) } ?? "")
        let boardModel = sanitizeCmdValue(manifest.boardModel)
        let boardId = sanitizeCmdValue(manifest.boardId)
        let editionIndex = max(1, manifest.editionIndex)
        let imageRelPath = sanitizeCmdValue(manifest.imageRelativePath.replacingOccurrences(of: "/", with: "\\"))
        let bootBinName = sanitizeCmdValue(manifest.bootBinName)
        let ramStr = String(format: "%.2f", manifest.ramGiB)

        let script = """
        @echo off
        setlocal enabledelayedexpansion

        REM ============================================================================
        REM AsiWin Universal Phase-2 Pure-WinPE Unattended Native 4Kn NTFS Installer
        REM Target: \(boardModel) [\(boardId.uppercased()), \(manifest.screenWidth)x\(manifest.screenHeight), \(manifest.speakerCount) speakers, \(ramStr) GiB guest RAM]
        REM Uses ONLY native WinPE boot.wim System32 tools - pure CMD!
        REM ============================================================================

        echo ========================================================================
        echo  AsiWin Phase-2 Pure-WinPE Unattended Windows 11 ARM64 Deployer
        echo ========================================================================

        REM Baked-in manifest constants from Swift generation time (zero JSON parsing in WinPE;
        REM live GPT Unique Partition GUIDs are also patched in at staging time right after Stage 2)
        set "EXPECTED_WIN11_GUID=\(win11Guid)"
        set "EXPECTED_WINESP_GUID=\(winEspGuid)"
        set "EXPECTED_TMP_GUID=\(tmpGuid)"
        set "EXPECTED_STUB_GUID=\(stubGuid)"
        set "BOARD_MODEL=\(boardModel)"
        set "BOARD_ID=\(boardId)"
        set "EDITION_INDEX=\(editionIndex)"
        set "IMAGE_REL_PATH=\(imageRelPath)"
        set "BOOT_BIN_NAME=\(bootBinName)"

        REM ----------------------------------------------------------------------------
        REM 1. Locate ASIWIN_TMP Staging Volume Carrying \(deployManifestFileName)
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 1/9: Locating \(deployManifestFileName) staging volume...
        set "STAGE_DRV="
        if not "%~1"=="" (
            if exist "%~1\\\(deployManifestFileName)" set "STAGE_DRV=%~1"
        )
        if not defined STAGE_DRV (
            if exist "%~d0\\\(deployManifestFileName)" set "STAGE_DRV=%~d0"
        )
        if not defined STAGE_DRV (
            for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
                if not defined STAGE_DRV (
                    if exist "%%D:\\\(deployManifestFileName)" set "STAGE_DRV=%%D:"
                )
            )
        )
        if not defined STAGE_DRV (
            echo [AsiWin-Phase2] FATAL: Could not locate \(deployManifestFileName) on any volume.
            goto :fail
        )
        set "MANIFEST_PATH=%STAGE_DRV%\\\(deployManifestFileName)"
        echo [AsiWin-Phase2] Staging volume: %STAGE_DRV%\\ [manifest=%MANIFEST_PATH%]
        echo [AsiWin-Phase2] Target config : board=%BOARD_MODEL% [%BOARD_ID%] edition=%EDITION_INDEX% image=%IMAGE_REL_PATH%
        echo [AsiWin-Phase2] Expected WIN11 GPT GUID : %EXPECTED_WIN11_GUID%
        echo [AsiWin-Phase2] Expected WINESP GPT GUID: %EXPECTED_WINESP_GUID%

        if /I "%STAGE_DRV%"=="W:" (
            echo [AsiWin-Phase2] SAFETY ABORT: Staging volume is mounted at W:; refusing to reassign W:.
            goto :fail
        )
        if /I "%STAGE_DRV%"=="S:" (
            echo [AsiWin-Phase2] SAFETY ABORT: Staging volume is mounted at S:; refusing to reassign S:.
            goto :fail
        )

        REM ----------------------------------------------------------------------------
        REM 2. STRICT GPT Partition Type & Label Verification via diskpart BEFORE FORMAT!
        REM    NEVER touches macOS APFS, Apple iSCPreboot, Recovery, HFS+, or ASIWIN_TMP.
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 2/9: Scanning GPT partitions with strict macOS safety guards...
        set "WIN11_DISK="
        set "WIN11_PART="
        set "WIN11_MATCHES=0"
        set "WINESP_DISK="
        set "WINESP_PART="
        set "WINESP_MATCHES=0"
        set "WINESP_FB_DISK="
        set "WINESP_FB_PART="
        set "WINESP_FB_MATCHES=0"

        (
            echo list disk
            echo exit
        ) > "X:\\asiwin_dp_disks.txt"
        diskpart.exe /s "X:\\asiwin_dp_disks.txt" > "X:\\asiwin_dp_disks_out.txt"
        if errorlevel 1 (
            echo [AsiWin-Phase2] FATAL: diskpart.exe list disk failed.
            goto :fail
        )

        for /f "usebackq tokens=1,2" %%A in ("X:\\asiwin_dp_disks_out.txt") do (
            if /I "%%A"=="Disk" if not "%%B"=="###" (
                call :scan_disk %%B
            )
        )

        if "%WINESP_MATCHES%"=="0" if "%WINESP_FB_MATCHES%"=="1" (
            set "WINESP_DISK=%WINESP_FB_DISK%"
            set "WINESP_PART=%WINESP_FB_PART%"
            set "WINESP_MATCHES=1"
        )

        if not "%WIN11_MATCHES%"=="1" (
            echo [AsiWin-Phase2] SAFETY ABORT: Expected exactly 1 verified WIN11 Basic Data partition, found %WIN11_MATCHES%! Refusing to format.
            goto :fail
        )
        if not "%WINESP_MATCHES%"=="1" (
            echo [AsiWin-Phase2] SAFETY ABORT: Expected exactly 1 verified WINESP FAT32 partition, found %WINESP_MATCHES%!
            goto :fail
        )
        if "%WIN11_DISK%:%WIN11_PART%"=="%WINESP_DISK%:%WINESP_PART%" (
            echo [AsiWin-Phase2] SAFETY ABORT: WIN11 and WINESP resolved to the same partition!
            goto :fail
        )

        REM Final pre-format re-verification of WIN11 partition GPT type and exact volume label
        (
            echo select disk %WIN11_DISK%
            echo select partition %WIN11_PART%
            echo detail partition
            echo exit
        ) > "X:\\asiwin_dp_recheck.txt"
        diskpart.exe /s "X:\\asiwin_dp_recheck.txt" > "X:\\asiwin_dp_recheck_out.txt"
        if errorlevel 1 (
            echo [AsiWin-Phase2] SAFETY ABORT: Pre-format detail partition recheck failed!
            goto :fail
        )
        set "RECHECK_TYPE="
        set "RECHECK_LABEL_OK=0"
        for /f "usebackq tokens=1,2 delims=: " %%A in ("X:\\asiwin_dp_recheck_out.txt") do (
            if /I "%%A"=="Type" if not defined RECHECK_TYPE set "RECHECK_TYPE=%%B"
        )
        if /I not "%RECHECK_TYPE%"=="EBD0A0A2-B9E5-4433-87C0-68B6B72699C7" (
            echo [AsiWin-Phase2] SAFETY ABORT: Pre-format recheck failed - target GPT type is %RECHECK_TYPE%, not Microsoft Basic Data!
            goto :fail
        )
        for /f "usebackq tokens=1,2,3,4,5" %%A in ("X:\\asiwin_dp_recheck_out.txt") do (
            if "%%A"=="*" if /I "%%B"=="Volume" (
                if /I "%%D"=="WIN11" set "RECHECK_LABEL_OK=1"
                if /I "%%E"=="WIN11" set "RECHECK_LABEL_OK=1"
            )
        )
        if not "%RECHECK_LABEL_OK%"=="1" (
            echo [AsiWin-Phase2] SAFETY ABORT: Pre-format recheck failed - target volume label is not WIN11!
            goto :fail
        )

        echo [AsiWin-Phase2] Verified WIN11  : Disk %WIN11_DISK% Partition %WIN11_PART%
        echo [AsiWin-Phase2] Verified WINESP : Disk %WINESP_DISK% Partition %WINESP_PART%
        echo [AsiWin-Phase2] Formatting verified WIN11 partition to native 4Kn NTFS unit=4096...
        (
            echo select disk %WIN11_DISK%
            echo select partition %WIN11_PART%
            echo remove noerr
            echo format fs=ntfs quick unit=4096 label="WIN11"
            echo assign letter=W
            echo select disk %WINESP_DISK%
            echo select partition %WINESP_PART%
            echo remove noerr
            echo assign letter=S
            echo exit
        ) > "X:\\asiwin_format_win11.txt"
        diskpart.exe /s "X:\\asiwin_format_win11.txt"
        if errorlevel 1 (
            echo [AsiWin-Phase2] FATAL: diskpart.exe format fs=ntfs quick unit=4096 failed, rc=!ERRORLEVEL!
            goto :fail
        )
        if not exist "W:\\" (
            echo [AsiWin-Phase2] FATAL: W:\\ did not mount after diskpart format/assign!
            goto :fail
        )
        if not exist "S:\\" (
            echo [AsiWin-Phase2] FATAL: S:\\ did not mount after diskpart assign!
            goto :fail
        )

        REM ----------------------------------------------------------------------------
        REM 3. Apply Windows 11 ARM64 Image via DISM
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 3/9: Applying Windows 11 ARM64 image to W:\\ ...
        set "STAGE_ROOT=%STAGE_DRV%\\AsiWinStaging"
        set "IMAGE_PATH=%STAGE_DRV%\\%IMAGE_REL_PATH%"
        if not exist "%IMAGE_PATH%" (
            if exist "%STAGE_ROOT%\\sources\\install.wim" (
                set "IMAGE_PATH=%STAGE_ROOT%\\sources\\install.wim"
            ) else if exist "%STAGE_ROOT%\\sources\\install.esd" (
                set "IMAGE_PATH=%STAGE_ROOT%\\sources\\install.esd"
            ) else if exist "%STAGE_DRV%\\sources\\install.wim" (
                set "IMAGE_PATH=%STAGE_DRV%\\sources\\install.wim"
            ) else if exist "%STAGE_DRV%\\sources\\install.esd" (
                set "IMAGE_PATH=%STAGE_DRV%\\sources\\install.esd"
            )
        )
        if not exist "%IMAGE_PATH%" (
            echo [AsiWin-Phase2] FATAL: Neither install.wim nor install.esd found on %STAGE_DRV%\\!
            goto :fail
        )
        echo [AsiWin-Phase2] Running dism.exe /Apply-Image /ImageFile:"%IMAGE_PATH%" /Index:%EDITION_INDEX% /ApplyDir:W:\\
        dism.exe /Apply-Image /ImageFile:"%IMAGE_PATH%" /Index:%EDITION_INDEX% /ApplyDir:W:\\
        if errorlevel 1 (
            echo [AsiWin-Phase2] FATAL: dism.exe /Apply-Image failed, rc=!ERRORLEVEL!
            goto :fail
        )

        REM ----------------------------------------------------------------------------
        REM 4. Inject Signed Apple Silicon WDK Drivers + Optional WDDM + Borealis UMDs + Vulkan ICD
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 4/9: Injecting Apple Silicon ARM64 drivers via DISM...
        mkdir "W:\\AsiWin" >nul 2>&1
        set "DRIVERS_DIR=%STAGE_ROOT%\\Drivers"
        if not exist "%DRIVERS_DIR%" if exist "%STAGE_DRV%\\Drivers" set "DRIVERS_DIR=%STAGE_DRV%\\Drivers"
        if exist "%DRIVERS_DIR%" (
            if exist "%DRIVERS_DIR%\\AsiWinTestCert.cer" (
                copy /Y "%DRIVERS_DIR%\\AsiWinTestCert.cer" "W:\\AsiWin\\AsiWinTestCert.cer" >nul 2>&1
            )
            dism.exe /Image:W:\\ /Add-Driver /Driver:"%DRIVERS_DIR%" /Recurse /ForceUnsigned
            if errorlevel 1 (
                echo [AsiWin-Phase2] FATAL: dism.exe /Add-Driver failed, rc=!ERRORLEVEL!
                goto :fail
            )
            if exist "%DRIVERS_DIR%\\AppleMedia\\AppleMediaMft.dll" (
                echo [AsiWin-Phase2] Staging AppleMediaMft.dll -> W:\\AsiWin\\AppleMediaMft.dll
                copy /Y "%DRIVERS_DIR%\\AppleMedia\\AppleMediaMft.dll" "W:\\AsiWin\\AppleMediaMft.dll" >nul 2>&1
            )
        )

        set "WDDM_DIR=%STAGE_ROOT%\\AppleAgxWddm"
        if not exist "%WDDM_DIR%" set "WDDM_DIR=%DRIVERS_DIR%\\AppleAgxWddm"
        if exist "%WDDM_DIR%\\AppleAgxWddm.inf" (
            echo [AsiWin-Phase2] Injecting optional Borealis WDDM 3D driver AppleAgxWddm.inf via DISM...
            dism.exe /Image:W:\\ /Add-Driver /Driver:"%WDDM_DIR%" /ForceUnsigned
            if errorlevel 1 (
                echo [AsiWin-Phase2] WARN: Optional AppleAgxWddm DISM injection returned rc=!ERRORLEVEL!
            )
        )

        set "ACTIVE_VK_ICD="
        set "BOREALIS_DIR=%STAGE_ROOT%\\BorealisUMD"
        if not exist "%BOREALIS_DIR%" set "BOREALIS_DIR=%DRIVERS_DIR%\\BorealisUMD"
        if exist "%BOREALIS_DIR%" (
            echo [AsiWin-Phase2] Staging Borealis UMDs...
            mkdir "W:\\AsiWin\\BorealisUMD" >nul 2>&1
            for %%F in ("%BOREALIS_DIR%\\AuroraD3D11Triton.dll" "%BOREALIS_DIR%\\AuroraD3D12*.dll" "%BOREALIS_DIR%\\vulkan_asahi.dll" "%BOREALIS_DIR%\\dxvk_*.dll" "%BOREALIS_DIR%\\asahi_d3dkmt_icd.json") do (
                if exist "%%~F" (
                    copy /Y "%%~F" "W:\\Windows\\System32\\%%~nxF" >nul 2>&1
                    copy /Y "%%~F" "W:\\AsiWin\\BorealisUMD\\%%~nxF" >nul 2>&1
                )
            )
            if exist "W:\\Windows\\System32\\vulkan_asahi.dll" if exist "W:\\Windows\\System32\\asahi_d3dkmt_icd.json" (
                set "ACTIVE_VK_ICD=C:\\Windows\\System32\\asahi_d3dkmt_icd.json"
            )
        )

        set "VK_DIR=%STAGE_ROOT%\\VulkanICD"
        if exist "%VK_DIR%" (
            if exist "%VK_DIR%\\AppleAgxVkIcd.dll" (
                echo [AsiWin-Phase2] Staging AppleAgx Vulkan ICD -> W:\\Windows\\System32\\AppleAgxVkIcd.dll
                copy /Y "%VK_DIR%\\AppleAgxVkIcd.dll" "W:\\Windows\\System32\\AppleAgxVkIcd.dll" >nul 2>&1
            )
            if exist "%VK_DIR%\\apple_agx_icd.json" (
                copy /Y "%VK_DIR%\\apple_agx_icd.json" "W:\\Windows\\System32\\apple_agx_icd.json" >nul 2>&1
                if not defined ACTIVE_VK_ICD (
                    set "ACTIVE_VK_ICD=C:\\Windows\\System32\\apple_agx_icd.json"
                )
            )
        )

        if defined ACTIVE_VK_ICD if exist "W:\\Windows\\System32\\config\\SOFTWARE" (
            echo [AsiWin-Phase2] Registering single-entry Khronos Vulkan ICD in offline SOFTWARE hive: !ACTIVE_VK_ICD!
            reg.exe load HKLM\\ASIWIN_OFFLINE_VK "W:\\Windows\\System32\\config\\SOFTWARE" >nul 2>&1
            if not errorlevel 1 (
                reg.exe delete "HKLM\\ASIWIN_OFFLINE_VK\\Khronos\\Vulkan\\Drivers" /v "C:\\Windows\\System32\\asahi_d3dkmt_icd.json" /f >nul 2>&1
                reg.exe delete "HKLM\\ASIWIN_OFFLINE_VK\\Khronos\\Vulkan\\Drivers" /v "C:\\Windows\\System32\\apple_agx_icd.json" /f >nul 2>&1
                reg.exe add "HKLM\\ASIWIN_OFFLINE_VK\\Khronos\\Vulkan\\Drivers" /v "!ACTIVE_VK_ICD!" /t REG_DWORD /d 0 /f >nul 2>&1
                reg.exe unload HKLM\\ASIWIN_OFFLINE_VK >nul 2>&1
            )
        )

        REM ----------------------------------------------------------------------------
        REM 5. Copy Local Host-Extracted vendorfw into Windows Drivers & AsiWin Firmware
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 5/9: Staging local vendorfw firmware blobs...
        set "FW_DIR=%STAGE_ROOT%\\Firmware"
        if not exist "%FW_DIR%" if exist "%STAGE_DRV%\\Firmware" set "FW_DIR=%STAGE_DRV%\\Firmware"
        if exist "%FW_DIR%" (
            if exist "%FW_DIR%\\brcm" (
                mkdir "W:\\Windows\\System32\\drivers\\brcm" >nul 2>&1
                xcopy.exe "%FW_DIR%\\brcm\\*" "W:\\Windows\\System32\\drivers\\brcm\\" /E /I /Y /H >nul
                mkdir "W:\\Windows\\System32\\drivers\\AppleWlanBt\\firmware\\brcm" >nul 2>&1
                xcopy.exe "%FW_DIR%\\brcm\\*" "W:\\Windows\\System32\\drivers\\AppleWlanBt\\firmware\\brcm\\" /E /I /Y /H >nul
            )
            if exist "%FW_DIR%\\AppleFirmware" (
                mkdir "W:\\Windows\\System32\\drivers\\AppleFirmware" >nul 2>&1
                xcopy.exe "%FW_DIR%\\AppleFirmware\\*" "W:\\Windows\\System32\\drivers\\AppleFirmware\\" /E /I /Y /H >nul
                if not exist "W:\\Windows\\System32\\drivers\\AppleFirmware\\isp\\isp-setfile-j413.bin" (
                    if exist "W:\\Windows\\System32\\drivers\\AppleFirmware\\isp\\isp-setfile-j415.bin" (
                        copy /Y "W:\\Windows\\System32\\drivers\\AppleFirmware\\isp\\isp-setfile-j415.bin" "W:\\Windows\\System32\\drivers\\AppleFirmware\\isp\\isp-setfile-j413.bin" >nul 2>&1
                    )
                )
            )
            mkdir "W:\\AsiWin\\Firmware" >nul 2>&1
            xcopy.exe "%FW_DIR%\\*" "W:\\AsiWin\\Firmware\\" /E /I /Y /H >nul
        )

        REM ----------------------------------------------------------------------------
        REM 6. Stage Unattend.xml, SetupComplete.cmd, BootGuard & AsiWin Helper Tools
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 6/9: Staging Unattend.xml, SetupComplete.cmd, and helper tools...
        mkdir "W:\\Windows\\Panther" >nul 2>&1
        mkdir "W:\\Windows\\Setup\\Scripts" >nul 2>&1
        mkdir "W:\\AsiWin" >nul 2>&1

        if exist "%STAGE_ROOT%\\\(unattendXmlFileName)" (
            copy /Y "%STAGE_ROOT%\\\(unattendXmlFileName)" "W:\\Windows\\Panther\\Unattend.xml" >nul
        ) else if exist "%STAGE_DRV%\\\(unattendXmlFileName)" (
            copy /Y "%STAGE_DRV%\\\(unattendXmlFileName)" "W:\\Windows\\Panther\\Unattend.xml" >nul
        )

        if exist "%STAGE_ROOT%\\Specialize.xml" if exist "W:\\Windows\\System32\\Sysprep\\ActionFiles\\Specialize.xml" (
            if not exist "W:\\Windows\\System32\\Sysprep\\ActionFiles\\Specialize.xml.asiwin-orig" (
                copy /Y "W:\\Windows\\System32\\Sysprep\\ActionFiles\\Specialize.xml" "W:\\Windows\\System32\\Sysprep\\ActionFiles\\Specialize.xml.asiwin-orig" >nul 2>&1
            )
            copy /Y "%STAGE_ROOT%\\Specialize.xml" "W:\\Windows\\System32\\Sysprep\\ActionFiles\\Specialize.xml" >nul 2>&1
        )

        if exist "%STAGE_ROOT%\\SetupComplete.cmd" (
            copy /Y "%STAGE_ROOT%\\SetupComplete.cmd" "W:\\Windows\\Setup\\Scripts\\SetupComplete.cmd" >nul
        ) else if exist "%STAGE_DRV%\\SetupComplete.cmd" (
            copy /Y "%STAGE_DRV%\\SetupComplete.cmd" "W:\\Windows\\Setup\\Scripts\\SetupComplete.cmd" >nul
        ) else (
            (
                echo @echo off
                echo reg.exe add "HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\OOBE" /v BypassNRO /t REG_DWORD /d 1 /f ^>nul
                echo reg.exe add "HKLM\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Power" /v HiberbootEnabled /t REG_DWORD /d 0 /f ^>nul
                echo powercfg.exe /h off ^>nul 2^>^&1
                echo if exist "C:\\AsiWin\\AsiWinTestCert.cer" certutil.exe -addstore -f ROOT "C:\\AsiWin\\AsiWinTestCert.cer" ^>nul
                echo if exist "C:\\AsiWin\\AsiWinTestCert.cer" certutil.exe -addstore -f TrustedPublisher "C:\\AsiWin\\AsiWinTestCert.cer" ^>nul
                echo if exist "C:\\AsiWin\\AppleMediaMft.dll" regsvr32.exe /s "C:\\AsiWin\\AppleMediaMft.dll"
            ) > "W:\\Windows\\Setup\\Scripts\\SetupComplete.cmd"
        )

        if exist "%STAGE_ROOT%\\harden_windows_update.ps1" (
            copy /Y "%STAGE_ROOT%\\harden_windows_update.ps1" "W:\\AsiWin\\harden_windows_update.ps1" >nul 2>&1
        )
        if exist "%STAGE_DRV%\\\(StagingReclaimManager.firstBootScriptFileName)" (
            copy /Y "%STAGE_DRV%\\\(StagingReclaimManager.firstBootScriptFileName)" "W:\\AsiWin\\\(StagingReclaimManager.firstBootScriptFileName)" >nul 2>&1
        )
        if exist "%STAGE_ROOT%\\Drivers\\AsiWinAgent\\AsiWinAgent.exe" (
            copy /Y "%STAGE_ROOT%\\Drivers\\AsiWinAgent\\AsiWinAgent.exe" "W:\\AsiWin\\AsiWinAgent.exe" >nul 2>&1
        )
        if exist "%STAGE_ROOT%\\Tools\\asiwin_diag.exe" (
            copy /Y "%STAGE_ROOT%\\Tools\\asiwin_diag.exe" "W:\\AsiWin\\asiwin_diag.exe" >nul 2>&1
        ) else if exist "%STAGE_ROOT%\\Drivers\\asiwin_diag.exe" (
            copy /Y "%STAGE_ROOT%\\Drivers\\asiwin_diag.exe" "W:\\AsiWin\\asiwin_diag.exe" >nul 2>&1
        )
        if defined BOOT_BIN_NAME if exist "%STAGE_ROOT%\\%BOOT_BIN_NAME%" (
            copy /Y "%STAGE_ROOT%\\%BOOT_BIN_NAME%" "W:\\AsiWin\\%BOOT_BIN_NAME%" >nul 2>&1
        )

        REM ----------------------------------------------------------------------------
        REM 7. Build 4-Entry Battle-Ready UEFI BCD on WINESP
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 7/9: Creating 4-entry UEFI BCD on WINESP S:\\EFI\\Microsoft\\Boot\\BCD ...
        bcdboot.exe W:\\Windows /s S: /f UEFI
        if errorlevel 1 (
            echo [AsiWin-Phase2] FATAL: bcdboot.exe failed, rc=!ERRORLEVEL!
            goto :fail
        )

        set "BCD_STORE=S:\\EFI\\Microsoft\\Boot\\BCD"
        set "GOLDEN_DESC=Windows 11 ARM64 (AsiWin Golden)"
        set "SAFE_DESC=Windows 11 ARM64 (AsiWin Safe Mode + EMS)"
        set "DIAG_DESC=Windows 11 ARM64 (AsiWin Diagnostics + EMS)"

        bcdedit.exe /store "%BCD_STORE%" /set {default} description "!GOLDEN_DESC!"
        if errorlevel 1 goto :bcd_fail
        bcdedit.exe /store "%BCD_STORE%" /set {default} hypervisorlaunchtype off
        if errorlevel 1 goto :bcd_fail
        bcdedit.exe /store "%BCD_STORE%" /set {default} testsigning on
        if errorlevel 1 goto :bcd_fail
        bcdedit.exe /store "%BCD_STORE%" /set {default} nointegritychecks on
        if errorlevel 1 goto :bcd_fail
        bcdedit.exe /store "%BCD_STORE%" /set {default} recoveryenabled no
        bcdedit.exe /store "%BCD_STORE%" /set {default} bootmenupolicy Standard
        bcdedit.exe /store "%BCD_STORE%" /set {bootmgr} timeout 5

        REM Mirror ASIBOOT0 payload to S:\\m1n1\\boot.bin for cable-free m1n1-dev chainloading
        if defined BOOT_BIN_NAME if exist "%STAGE_ROOT%\\%BOOT_BIN_NAME%" (
            mkdir "S:\\m1n1" >nul 2>&1
            copy /Y "%STAGE_ROOT%\\%BOOT_BIN_NAME%" "S:\\m1n1\\boot.bin" >nul 2>&1
        )

        REM Entry 2: Safe Mode + EMS
        set "SAFE_GUID="
        for /f "tokens=2 delims={}" %%G in ('bcdedit.exe /store "%BCD_STORE%" /copy {default} /d "!SAFE_DESC!"') do (
            if not "%%G"=="" set "SAFE_GUID={%%G}"
        )
        if defined SAFE_GUID (
            bcdedit.exe /store "%BCD_STORE%" /set !SAFE_GUID! safeboot minimal
            bcdedit.exe /store "%BCD_STORE%" /set !SAFE_GUID! ems on
        )

        REM Entry 3: Rescue WinPE ramdisk S:\\sources\\rescue.wim
        if not exist "S:\\sources\\rescue.wim" if exist "S:\\sources\\boot.wim" (
            copy /Y "S:\\sources\\boot.wim" "S:\\sources\\rescue.wim" >nul 2>&1
        )
        bcdedit.exe /store "%BCD_STORE%" /create {ramdiskoptions} /d "AsiWin Ramdisk Options" >nul 2>&1
        bcdedit.exe /store "%BCD_STORE%" /set {ramdiskoptions} ramdisksdidevice partition=S:
        bcdedit.exe /store "%BCD_STORE%" /set {ramdiskoptions} ramdisksdipath "\\EFI\\Microsoft\\Boot\\boot.sdi"
        set "RESCUE_GUID="
        for /f "tokens=2 delims={}" %%G in ('bcdedit.exe /store "%BCD_STORE%" /create /application osloader /d "AsiWin Rescue WinPE"') do (
            if not "%%G"=="" set "RESCUE_GUID={%%G}"
        )
        if defined RESCUE_GUID (
            bcdedit.exe /store "%BCD_STORE%" /set !RESCUE_GUID! device "ramdisk=[S:]\\sources\\rescue.wim,{ramdiskoptions}"
            bcdedit.exe /store "%BCD_STORE%" /set !RESCUE_GUID! osdevice "ramdisk=[S:]\\sources\\rescue.wim,{ramdiskoptions}"
            bcdedit.exe /store "%BCD_STORE%" /set !RESCUE_GUID! path "\\Windows\\System32\\winload.efi"
            bcdedit.exe /store "%BCD_STORE%" /set !RESCUE_GUID! systemroot "\\Windows"
            bcdedit.exe /store "%BCD_STORE%" /set !RESCUE_GUID! winpe yes
            bcdedit.exe /store "%BCD_STORE%" /set !RESCUE_GUID! detecthal yes
            bcdedit.exe /store "%BCD_STORE%" /displayorder !RESCUE_GUID! /addlast
        )

        REM Entry 4: Diagnostics + EMS
        set "DIAG_GUID="
        for /f "tokens=2 delims={}" %%G in ('bcdedit.exe /store "%BCD_STORE%" /copy {default} /d "!DIAG_DESC!"') do (
            if not "%%G"=="" set "DIAG_GUID={%%G}"
        )
        if defined DIAG_GUID (
            bcdedit.exe /store "%BCD_STORE%" /set !DIAG_GUID! ems on
            bcdedit.exe /store "%BCD_STORE%" /set !DIAG_GUID! bootlog yes
            bcdedit.exe /store "%BCD_STORE%" /set !DIAG_GUID! sos on
        )

        REM ----------------------------------------------------------------------------
        REM 8. Verify 4Kn NTFS Volume Cleanliness via chkdsk + fsutil dirty query
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 8/9: Running chkdsk.exe W: /f /x and checking NTFS dirty bit...
        chkdsk.exe W: /f /x
        if errorlevel 1 (
            echo [AsiWin-Phase2] FATAL: chkdsk.exe W: /f /x reported filesystem errors, rc=!ERRORLEVEL!
            goto :fail
        )
        fsutil.exe dirty query W: > "X:\\asiwin_dirty.txt" 2>&1
        type "X:\\asiwin_dirty.txt"
        set "DIRTY_CLEAN=0"
        for /f "usebackq delims=" %%L in ("X:\\asiwin_dirty.txt") do (
            set "DLINE=%%L"
            if /I not "!DLINE:NOT Dirty=!"=="!DLINE!" set "DIRTY_CLEAN=1"
        )
        if not "%DIRTY_CLEAN%"=="1" (
            echo [AsiWin-Phase2] FATAL: WIN11 NTFS volume W: still has dirty bit set after chkdsk!
            goto :fail
        )

        REM ----------------------------------------------------------------------------
        REM 9. Write Phase-2 Completion Marker & Reboot Cleanly into Windows 11 ARM64
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 9/9: Writing \(phase2CompletionMarkerFileName) and rebooting...
        set "MARKER_STAGE=%STAGE_DRV%\\\(phase2CompletionMarkerFileName)"
        mkdir "S:\\EFI\\ASIWIN" >nul 2>&1
        set "MARKER_ESP=S:\\EFI\\ASIWIN\\phase2_complete.flag"
        (
            echo {
            echo   "schemaVersion": 2,
            echo   "win11PartitionGuid": "%EXPECTED_WIN11_GUID%",
            echo   "winEspPartitionGuid": "%EXPECTED_WINESP_GUID%",
            echo   "asiWinTmpPartitionGuid": "%EXPECTED_TMP_GUID%",
            echo   "boardModel": "%BOARD_MODEL%",
            echo   "deployer": "winpe-cmd",
            echo   "status": "phase2_deployed"
            echo }
        ) > "%MARKER_STAGE%"
        copy /Y "%MARKER_STAGE%" "%MARKER_ESP%" >nul 2>&1

        echo [AsiWin-Phase2] Phase-2 deployment COMPLETE! Rebooting cleanly into Windows 11 ARM64...
        wpeutil.exe reboot
        endlocal & exit /b 0

        REM ============================================================================
        REM Helper Subroutines (Pure CMD built-ins + diskpart.exe only)
        REM ============================================================================

        :scan_disk
        set "CUR_DISK=%~1"
        (
            echo select disk %CUR_DISK%
            echo list partition
            echo exit
        ) > "X:\\asiwin_dp_parts.txt"
        diskpart.exe /s "X:\\asiwin_dp_parts.txt" > "X:\\asiwin_dp_parts_out.txt"
        if errorlevel 1 exit /b 0
        for /f "usebackq tokens=1,2" %%A in ("X:\\asiwin_dp_parts_out.txt") do (
            if /I "%%A"=="Partition" if not "%%B"=="###" (
                call :inspect_partition %CUR_DISK% %%B
            )
        )
        exit /b 0

        :inspect_partition
        set "IP_DISK=%~1"
        set "IP_PART=%~2"
        (
            echo select disk %IP_DISK%
            echo select partition %IP_PART%
            echo detail partition
            echo exit
        ) > "X:\\asiwin_dp_detail.txt"
        diskpart.exe /s "X:\\asiwin_dp_detail.txt" > "X:\\asiwin_dp_detail_out.txt"
        if errorlevel 1 exit /b 0

        set "PART_TYPE="
        for /f "usebackq tokens=1,2 delims=: " %%A in ("X:\\asiwin_dp_detail_out.txt") do (
            if /I "%%A"=="Type" if not defined PART_TYPE set "PART_TYPE=%%B"
        )
        if not defined PART_TYPE exit /b 0

        REM HARD SAFETY GUARD: NEVER touch Apple APFS, iSCPreboot, Recovery, Apple_Boot, HFS+, or CoreStorage!
        if /I "%PART_TYPE%"=="7C3457EF-0000-11AA-AA11-00306543ECAC" exit /b 0
        if /I "%PART_TYPE%"=="69646961-6700-11AA-AA11-00306543ECAC" exit /b 0
        if /I "%PART_TYPE%"=="52637672-7900-11AA-AA11-00306543ECAC" exit /b 0
        if /I "%PART_TYPE%"=="426F6F74-0000-11AA-AA11-00306543ECAC" exit /b 0
        if /I "%PART_TYPE%"=="48465300-0000-11AA-AA11-00306543ECAC" exit /b 0
        if /I "%PART_TYPE%"=="53746F72-6167-11AA-AA11-00306543ECAC" exit /b 0

        set "VOL_FOUND=0"
        set "VOL_TOK4="
        set "VOL_TOK5="
        set "VOL_TOK6="
        for /f "usebackq tokens=1,2,3,4,5,6" %%A in ("X:\\asiwin_dp_detail_out.txt") do (
            if "%%A"=="*" if /I "%%B"=="Volume" (
                set "VOL_FOUND=1"
                set "VOL_TOK4=%%D"
                set "VOL_TOK5=%%E"
                set "VOL_TOK6=%%F"
            )
        )
        if not "%VOL_FOUND%"=="1" exit /b 0

        REM Hard-reject any protected macOS, recovery, stub, or staging volume label
        if /I "%VOL_TOK4%"=="ASIWIN_TMP" exit /b 0
        if /I "%VOL_TOK5%"=="ASIWIN_TMP" exit /b 0
        if /I "%VOL_TOK4%"=="Macintosh" exit /b 0
        if /I "%VOL_TOK5%"=="Macintosh" exit /b 0
        if /I "%VOL_TOK4%"=="Recovery" exit /b 0
        if /I "%VOL_TOK5%"=="Recovery" exit /b 0
        if /I "%VOL_TOK4%"=="Preboot" exit /b 0
        if /I "%VOL_TOK5%"=="Preboot" exit /b 0
        if /I "%VOL_TOK4%"=="AsiWin" exit /b 0
        if /I "%VOL_TOK5%"=="AsiWin" exit /b 0

        set "CAND_LTR="
        set "CAND_LBL="
        set "CAND_FS="
        if /I "%VOL_TOK5%"=="WIN11" (
            set "CAND_LTR=%VOL_TOK4%"
            set "CAND_LBL=WIN11"
            set "CAND_FS=%VOL_TOK6%"
        )
        if /I "%VOL_TOK4%"=="WIN11" (
            set "CAND_LBL=WIN11"
            set "CAND_FS=%VOL_TOK5%"
        )
        if /I "%VOL_TOK5%"=="WINESP" (
            set "CAND_LTR=%VOL_TOK4%"
            set "CAND_LBL=WINESP"
            set "CAND_FS=%VOL_TOK6%"
        )
        if /I "%VOL_TOK4%"=="WINESP" (
            set "CAND_LBL=WINESP"
            set "CAND_FS=%VOL_TOK5%"
        )

        REM Match WIN11: strictly Microsoft Basic Data GPT Type GUID + exact volume label WIN11 + exFAT/NTFS
        if /I "%PART_TYPE%"=="EBD0A0A2-B9E5-4433-87C0-68B6B72699C7" (
            if /I "%CAND_LBL%"=="WIN11" (
                set "WIN11_FS_OK=0"
                if /I "%CAND_FS%"=="exFAT" set "WIN11_FS_OK=1"
                if /I "%CAND_FS%"=="NTFS" set "WIN11_FS_OK=1"
                if not "!WIN11_FS_OK!"=="1" exit /b 0
                if defined CAND_LTR (
                    if exist "!CAND_LTR!:\\\(deployManifestFileName)" exit /b 0
                    if /I "!CAND_LTR!:"=="%STAGE_DRV%" exit /b 0
                )
                set /a WIN11_MATCHES+=1
                set "WIN11_DISK=%IP_DISK%"
                set "WIN11_PART=%IP_PART%"
                echo [AsiWin-Phase2] Matched WIN11 candidate: Disk %IP_DISK% Partition %IP_PART% Type=%PART_TYPE% FS=%CAND_FS%
                exit /b 0
            )
            if /I "%CAND_LBL%"=="WINESP" if /I "%CAND_FS%"=="FAT32" (
                set /a WINESP_FB_MATCHES+=1
                set "WINESP_FB_DISK=%IP_DISK%"
                set "WINESP_FB_PART=%IP_PART%"
            )
            exit /b 0
        )

        REM Match WINESP: strictly EFI System Partition GPT Type GUID + exact label WINESP + FAT32
        if /I "%PART_TYPE%"=="C12A7328-F81F-11D2-BA4B-00A0C93EC93B" (
            if /I "%CAND_LBL%"=="WINESP" if /I "%CAND_FS%"=="FAT32" (
                set /a WINESP_MATCHES+=1
                set "WINESP_DISK=%IP_DISK%"
                set "WINESP_PART=%IP_PART%"
                echo [AsiWin-Phase2] Matched WINESP candidate: Disk %IP_DISK% Partition %IP_PART% Type=%PART_TYPE%
            )
        )
        exit /b 0

        :bcd_fail
        echo [AsiWin-Phase2] FATAL: bcdedit.exe configuration failed, rc=!ERRORLEVEL!
        goto :fail

        :fail
        echo [AsiWin-Phase2] DEPLOYMENT ABORTED. Staying in WinPE shell for inspection.
        endlocal & exit /b 1
        """
        return script.replacingOccurrences(of: "\n", with: "\r\n") + "\r\n"
    }

    public static func renderWinPEStartnetCmd() -> String {
        let script = """
        @echo off
        setlocal enabledelayedexpansion
        wpeinit
        if exist "X:\\AsiWin\\AsiWinAgent.exe" (
            echo [AsiWin] Starting live VLink agent: X:\\AsiWin\\AsiWinAgent.exe --console
            start "" /B X:\\AsiWin\\AsiWinAgent.exe --console
        )
        echo [AsiWin] Starting Phase-2 Unattended Windows 11 ARM64 Deployment...
        set "PS_EXE=%SystemRoot%\\System32\\WindowsPowerShell\\v1.0\\powershell.exe"
        for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
            if exist "%%D:\\\(deployManifestFileName)" (
                echo [AsiWin] Found \(deployManifestFileName) on %%D:\\
                set "HAS_PS=0"
                if exist "%PS_EXE%" set "HAS_PS=1"
                if "!HAS_PS!"=="0" (
                    where powershell.exe >nul 2>&1
                    if not errorlevel 1 (
                        set "PS_EXE=powershell.exe"
                        set "HAS_PS=1"
                    )
                )
                if "!HAS_PS!"=="1" (
                    if exist "%%D:\\AsiWinStaging\\\(phase2ScriptFileName)" (
                        "!PS_EXE!" -NoProfile -ExecutionPolicy Bypass -File "%%D:\\AsiWinStaging\\\(phase2ScriptFileName)"
                        goto :done
                    )
                    if exist "%%D:\\\(phase2ScriptFileName)" (
                        "!PS_EXE!" -NoProfile -ExecutionPolicy Bypass -File "%%D:\\\(phase2ScriptFileName)"
                        goto :done
                    )
                )
                if exist "%%D:\\AsiWinStaging\\\(phase2CmdScriptFileName)" (
                    call "%%D:\\AsiWinStaging\\\(phase2CmdScriptFileName)" "%%D:"
                    goto :done
                )
                if exist "%%D:\\\(phase2CmdScriptFileName)" (
                    call "%%D:\\\(phase2CmdScriptFileName)" "%%D:"
                    goto :done
                )
                echo [AsiWin] ERROR: Neither \(phase2CmdScriptFileName) nor runnable \(phase2ScriptFileName) found on %%D:\\.
                goto :done
            )
        )
        echo [AsiWin] ERROR: \(deployManifestFileName) not found on any volume! Dropping to WinPE shell.
        :done
        endlocal
        """
        return script.replacingOccurrences(of: "\n", with: "\r\n") + "\r\n"
    }
}
