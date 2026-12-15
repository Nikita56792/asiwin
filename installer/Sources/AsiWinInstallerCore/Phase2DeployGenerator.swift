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

// MARK: - ASIWIN_DEPLOY.json Schema v3 (Two-Stage Native Phase-2 WinPE Handoff — ZERO Passwords!)

public struct AsiWinDeployManifest: Codable, Equatable, Sendable {
    public let schemaVersion: Int
    public let createdAt: Date
    public let win11PartitionGuid: String
    public let winEspPartitionGuid: String
    public let asiWinTmpPartitionGuid: String
    public let asiWinStubPartitionGuid: String?
    public let el2VaultPartitionGuid: String?
    public let bootProfile: BootSecurityProfile
    public let whqlSigned: Bool
    public let boardModel: String           // e.g. "Mac14,2" or "Mac16,1"
    public let boardId: String              // e.g. "j413" or "j613"
    public let socId: String                // e.g. "t8112" or "t8132"
    public let editionIndex: Int
    public let imageFileName: String        // e.g. "install.wim" or "install.esd"
    public let imageRelativePath: String    // e.g. "AsiWinStaging/sources/install.wim"
    public let username: String             // Validated ASCII Windows account name
    public let displayName: String          // Optional Unicode display name (defaults to username)
    public let computerName: String         // Validated NetBIOS computer name (1..15 ASCII)
    public let adminUser: String            // Legacy alias synced with `username`
    public let locale: String               // e.g. "ru-RU" or "en-US"
    public let uiLanguage: String?          // Conditional — ONLY set when matched to WIM UILanguage
    public let inputLocale: String          // Semicolon-separated KLIDs (e.g. "0409:00000409;0419:00000419")
    public let bitLockerPolicy: BitLockerPolicy
    public let timezone: String             // Windows TimeZone ID, e.g. "UTC", "Russian Standard Time"
    public let ramGiB: Double               // Dynamic guest RAM (NEVER hardcoded 8!)
    public let hostRamGiB: Int              // Host physical RAM in GiB (8 / 16 / 24 / 32 / ...)
    public let screenWidth: Int
    public let screenHeight: Int
    public let speakerCount: Int
    public let winFlagsHex: String          // Unified 64-bit EL2 WIN_FLAGS mask (e.g. "0x0000000793cf13bf")
    public let bootBinName: String          // e.g. "asiwin-t8132-boot.bin"
    public let tpmtFirmwareName: String     // e.g. "tpmtfw-j413.bin"
    public let wlanBoardCodename: String    // e.g. "hokkaido" or "snake"
    public let wlanAntennaSku: String       // e.g. "X0", "X2", "X3"

    private enum CodingKeys: String, CodingKey {
        case schemaVersion, createdAt
        case win11PartitionGuid, winEspPartitionGuid, asiWinTmpPartitionGuid, asiWinStubPartitionGuid, el2VaultPartitionGuid
        case bootProfile, whqlSigned
        case boardModel, boardId, socId, editionIndex, imageFileName, imageRelativePath
        case username, displayName, computerName, adminUser
        case locale, uiLanguage, inputLocale, bitLockerPolicy, timezone
        case ramGiB, hostRamGiB, screenWidth, screenHeight, speakerCount
        case winFlagsHex, bootBinName, tpmtFirmwareName, wlanBoardCodename, wlanAntennaSku
    }

    public init(
        schemaVersion: Int = 3,
        createdAt: Date = Date(),
        win11PartitionGuid: String,
        winEspPartitionGuid: String,
        asiWinTmpPartitionGuid: String,
        asiWinStubPartitionGuid: String? = nil,
        el2VaultPartitionGuid: String? = Phase2DeployGenerator.placeholderVaultGuid,
        bootProfile: BootSecurityProfile = .gamingPerformance,
        whqlSigned: Bool = false,
        boardModel: String,
        boardId: String,
        socId: String = "t8112",
        editionIndex: Int = 1,
        imageFileName: String = "install.wim",
        imageRelativePath: String = "AsiWinStaging/sources/install.wim",
        username: String? = nil,
        displayName: String? = nil,
        computerName: String? = nil,
        adminUser: String = "User",
        locale: String = "en-US",
        uiLanguage: String? = nil,
        inputLocale: String = "0409:00000409",
        bitLockerPolicy: BitLockerPolicy = .disabledPreventAutoEncrypt,
        timezone: String = "UTC",
        ramGiB: Double,
        hostRamGiB: Int,
        screenWidth: Int,
        screenHeight: Int,
        speakerCount: Int,
        winFlagsHex: String = BootSecurityProfile.gamingPerformance.canonicalM4WinFlagsHex,
        bootBinName: String = "asiwin-t8112-boot.bin",
        tpmtFirmwareName: String = "tpmtfw-j413.bin",
        wlanBoardCodename: String = "hokkaido",
        wlanAntennaSku: String = ""
    ) {
        let resolvedUser = (username?.isEmpty == false ? username! : adminUser)
        let resolvedDisplay = (displayName?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty == false)
            ? displayName!.trimmingCharacters(in: .whitespacesAndNewlines)
            : resolvedUser
        let defaultHost = "ASIWIN-\(boardId.uppercased())"
        let resolvedComputer = (computerName?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty == false)
            ? computerName!.trimmingCharacters(in: .whitespacesAndNewlines)
            : String(defaultHost.prefix(15))

        self.schemaVersion = schemaVersion
        self.createdAt = createdAt
        self.win11PartitionGuid = Phase2DeployGenerator.normalizeGuid(win11PartitionGuid)
        self.winEspPartitionGuid = Phase2DeployGenerator.normalizeGuid(winEspPartitionGuid)
        self.asiWinTmpPartitionGuid = Phase2DeployGenerator.normalizeGuid(asiWinTmpPartitionGuid)
        self.asiWinStubPartitionGuid = asiWinStubPartitionGuid.map { Phase2DeployGenerator.normalizeGuid($0) }
        self.el2VaultPartitionGuid = el2VaultPartitionGuid.map { Phase2DeployGenerator.normalizeGuid($0) }
        self.bootProfile = bootProfile
        self.whqlSigned = whqlSigned
        self.boardModel = boardModel
        self.boardId = boardId
        self.socId = socId
        self.editionIndex = editionIndex
        self.imageFileName = imageFileName
        self.imageRelativePath = imageRelativePath
        self.username = resolvedUser
        self.displayName = resolvedDisplay
        self.computerName = resolvedComputer
        self.adminUser = resolvedUser
        self.locale = locale
        self.uiLanguage = uiLanguage
        self.inputLocale = inputLocale
        self.bitLockerPolicy = bitLockerPolicy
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

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.schemaVersion = try c.decodeIfPresent(Int.self, forKey: .schemaVersion) ?? 2
        self.createdAt = try c.decode(Date.self, forKey: .createdAt)
        self.win11PartitionGuid = try c.decode(String.self, forKey: .win11PartitionGuid)
        self.winEspPartitionGuid = try c.decode(String.self, forKey: .winEspPartitionGuid)
        self.asiWinTmpPartitionGuid = try c.decode(String.self, forKey: .asiWinTmpPartitionGuid)
        self.asiWinStubPartitionGuid = try c.decodeIfPresent(String.self, forKey: .asiWinStubPartitionGuid)
        self.el2VaultPartitionGuid = try c.decodeIfPresent(String.self, forKey: .el2VaultPartitionGuid)
        self.bootProfile = try c.decodeIfPresent(BootSecurityProfile.self, forKey: .bootProfile) ?? .gamingPerformance
        self.whqlSigned = try c.decodeIfPresent(Bool.self, forKey: .whqlSigned) ?? false
        self.boardModel = try c.decode(String.self, forKey: .boardModel)
        self.boardId = try c.decode(String.self, forKey: .boardId)
        self.socId = try c.decode(String.self, forKey: .socId)
        self.editionIndex = try c.decode(Int.self, forKey: .editionIndex)
        self.imageFileName = try c.decode(String.self, forKey: .imageFileName)
        self.imageRelativePath = try c.decode(String.self, forKey: .imageRelativePath)
        let decodedAdmin = try c.decodeIfPresent(String.self, forKey: .adminUser) ?? "User"
        let decodedUser = try c.decodeIfPresent(String.self, forKey: .username) ?? decodedAdmin
        self.username = decodedUser
        self.adminUser = decodedUser
        self.displayName = try c.decodeIfPresent(String.self, forKey: .displayName) ?? decodedUser
        let defaultHost = String("ASIWIN-\(self.boardId.uppercased())".prefix(15))
        self.computerName = try c.decodeIfPresent(String.self, forKey: .computerName) ?? defaultHost
        self.locale = try c.decodeIfPresent(String.self, forKey: .locale) ?? "en-US"
        self.uiLanguage = try c.decodeIfPresent(String.self, forKey: .uiLanguage)
        self.inputLocale = try c.decodeIfPresent(String.self, forKey: .inputLocale) ?? "0409:00000409"
        self.bitLockerPolicy = try c.decodeIfPresent(BitLockerPolicy.self, forKey: .bitLockerPolicy) ?? .disabledPreventAutoEncrypt
        self.timezone = try c.decode(String.self, forKey: .timezone)
        self.ramGiB = try c.decode(Double.self, forKey: .ramGiB)
        self.hostRamGiB = try c.decode(Int.self, forKey: .hostRamGiB)
        self.screenWidth = try c.decode(Int.self, forKey: .screenWidth)
        self.screenHeight = try c.decode(Int.self, forKey: .screenHeight)
        self.speakerCount = try c.decode(Int.self, forKey: .speakerCount)
        self.winFlagsHex = try c.decode(String.self, forKey: .winFlagsHex)
        self.bootBinName = try c.decode(String.self, forKey: .bootBinName)
        self.tpmtFirmwareName = try c.decode(String.self, forKey: .tpmtFirmwareName)
        self.wlanBoardCodename = try c.decode(String.self, forKey: .wlanBoardCodename)
        self.wlanAntennaSku = try c.decode(String.self, forKey: .wlanAntennaSku)
    }
}

// MARK: - Phase-2 WinPE Deploy Script, Unattend.xml, SetupComplete.cmd, AsiWinHealthSvc.ps1 & 5-Entry BCD Generator

public enum Phase2DeployGenerator {
    public static let deployManifestFileName = "ASIWIN_DEPLOY.json"
    public static let phase2ScriptFileName = "asiwin_phase2_deploy.ps1"
    public static let phase2CmdScriptFileName = "asiwin_phase2_deploy.cmd"
    public static let unattendXmlFileName = "Unattend.xml"
    public static let startnetCmdFileName = "startnet.cmd"
    public static let setupCompleteCmdFileName = "SetupComplete.cmd"
    public static let healthServiceScriptFileName = "AsiWinHealthSvc.ps1"
    public static let phase2CompletionMarkerFileName = "ASIWIN_PHASE2_COMPLETE.json"

    /// Sentinel placeholders patched live in bash right after `diskutil addPartition` allocates real GPT UUIDs.
    public static let placeholderWin11Guid = "00000000-0000-0000-0000-000000000011"
    public static let placeholderWinEspGuid = "00000000-0000-0000-0000-0000000000E5"
    public static let placeholderStagingGuid = "00000000-0000-0000-0000-0000000000AA"
    public static let placeholderStubGuid = "00000000-0000-0000-0000-0000000000A5"
    public static let placeholderVaultGuid = "00000000-0000-0000-0000-0000000000F1"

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
        if trimmed.hasSuffix("Standard Time") || trimmed == "UTC" {
            return trimmed
        }
        return "UTC"
    }

    // MARK: - Build & Serialize ASIWIN_DEPLOY.json (Schema v3 — ZERO Passwords!)

    public static func makeDeployManifest(
        hardware: HardwareSnapshot?,
        image: WindowsImageInfo?,
        options: InstallOptions,
        win11PartitionGuid: String = placeholderWin11Guid,
        winEspPartitionGuid: String = placeholderWinEspGuid,
        asiWinTmpPartitionGuid: String = placeholderStagingGuid,
        asiWinStubPartitionGuid: String? = placeholderStubGuid,
        el2VaultPartitionGuid: String? = placeholderVaultGuid,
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

        var setupCfg = options.windowsSetupConfig
        if setupCfg.detectedWimUILanguage == nil, let detectedLang = image?.detectedUILanguage {
            setupCfg.detectedWimUILanguage = detectedLang
        }

        let safeUser = sanitizeAdminUsername(setupCfg.username)
        let safeDisplay = setupCfg.effectiveDisplayName
        let safeComputer = sanitizeComputerName(setupCfg.computerName, fallbackBoardId: board.boardId)
        let winTz = mapIANATimezoneToWindows(setupCfg.timezone)
        let vaultGuid = options.provisionEl2Vault ? el2VaultPartitionGuid : nil

        return AsiWinDeployManifest(
            schemaVersion: 3,
            createdAt: Date(),
            win11PartitionGuid: win11PartitionGuid,
            winEspPartitionGuid: winEspPartitionGuid,
            asiWinTmpPartitionGuid: asiWinTmpPartitionGuid,
            asiWinStubPartitionGuid: asiWinStubPartitionGuid,
            el2VaultPartitionGuid: vaultGuid,
            bootProfile: options.bootProfile,
            whqlSigned: options.whqlSigned,
            boardModel: board.modelIdentifier,
            boardId: board.boardId,
            socId: hardware?.socProfile.socId ?? "t8112",
            editionIndex: max(1, options.selectedWimIndex),
            imageFileName: imageFileName,
            imageRelativePath: imageRelPath,
            username: safeUser,
            displayName: safeDisplay,
            computerName: safeComputer,
            adminUser: safeUser,
            locale: setupCfg.locale,
            uiLanguage: setupCfg.matchedUILanguageForUnattend,
            inputLocale: setupCfg.inputLocaleString,
            bitLockerPolicy: setupCfg.bitLockerPolicy,
            timezone: winTz,
            ramGiB: budget.guestRAMGiB,
            hostRamGiB: budget.hostRAMGiB,
            screenWidth: board.screenWidth,
            screenHeight: board.screenHeight,
            speakerCount: board.speakerCount,
            winFlagsHex: options.resolvedWinFlagsHex,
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
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if WindowsAccountValidator.validateUsername(trimmed).isEmpty {
            return trimmed
        }
        let allowed = trimmed.filter { $0.isASCII && ($0.isLetter || $0.isNumber || $0 == "_" || $0 == "-" || $0 == ".") }
            .trimmingCharacters(in: CharacterSet(charactersIn: "."))
        let clipped = String(allowed.prefix(20))
        if !clipped.isEmpty && WindowsAccountValidator.validateUsername(clipped).isEmpty {
            return clipped
        }
        return "User"
    }

    private static func sanitizeComputerName(_ raw: String, fallbackBoardId: String) -> String {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if WindowsAccountValidator.validateComputerName(trimmed).isEmpty {
            return trimmed
        }
        let fallback = String("ASIWIN-\(fallbackBoardId.uppercased())".prefix(15))
        return WindowsAccountValidator.validateComputerName(fallback).isEmpty ? fallback : "ASIWIN-MAC"
    }

    private static func xmlEscape(_ raw: String) -> String {
        raw.replacingOccurrences(of: "&", with: "&amp;")
            .replacingOccurrences(of: "<", with: "&lt;")
            .replacingOccurrences(of: ">", with: "&gt;")
            .replacingOccurrences(of: "\"", with: "&quot;")
            .replacingOccurrences(of: "'", with: "&apos;")
    }

    // MARK: - Modernized Unattend.xml (No deprecated SkipMachineOOBE/SkipUserOOBE, International-Core, UTF-16LE Base64 Password, HealthSvc + Unattend Scrub)

    public static func renderUnattendXml(
        manifest: AsiWinDeployManifest,
        password: RedactedSecret = .empty
    ) -> String {
        let user = xmlEscape(sanitizeAdminUsername(manifest.username))
        let display = xmlEscape(manifest.displayName.isEmpty ? manifest.username : manifest.displayName)
        let computer = xmlEscape(sanitizeComputerName(manifest.computerName, fallbackBoardId: manifest.boardId))
        let tz = xmlEscape(manifest.timezone)
        let model = xmlEscape(manifest.boardModel)
        let locale = xmlEscape(manifest.locale.isEmpty ? "en-US" : manifest.locale)
        let inputLocale = xmlEscape(manifest.inputLocale.isEmpty ? "0409:00000409" : manifest.inputLocale)
        let width = manifest.screenWidth
        let height = manifest.screenHeight

        let uiLangLine: String
        if let uiLang = manifest.uiLanguage, !uiLang.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            uiLangLine = "\n          <UILanguage>\(xmlEscape(uiLang))</UILanguage>"
        } else {
            uiLangLine = ""
        }

        let passwordXmlValue: String
        let passwordPlainTextFlag: String
        if !password.isEmpty {
            passwordXmlValue = WindowsAccountValidator.encodeUnattendPasswordBase64(password)
            passwordPlainTextFlag = "false"
        } else {
            passwordXmlValue = ""
            passwordPlainTextFlag = "true"
        }

        let bitLockerRunSync: String
        if manifest.bitLockerPolicy == .disabledPreventAutoEncrypt {
            bitLockerRunSync = """
                    <RunSynchronousCommand wcm:action="add">
                      <Order>2</Order>
                      <Path>reg add HKLM\\SYSTEM\\CurrentControlSet\\Control\\BitLocker /v PreventDeviceEncryption /t REG_DWORD /d 1 /f</Path>
                      <Description>Prevent automatic BitLocker encryption per user policy</Description>
                    </RunSynchronousCommand>
            """
        } else {
            bitLockerRunSync = ""
        }

        let whqlFlag = manifest.whqlSigned ? " -WhqlSigned" : ""
        let bootGuardCmd = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\\AsiWin\\harden_windows_update.ps1 -Online -BootProfile \(manifest.bootProfile.rawValue)\(whqlFlag)"
        let scrubCmdRaw = "powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"foreach ($p in @('C:\\Windows\\Panther\\Unattend.xml','C:\\Windows\\Panther\\unattend.xml','C:\\Windows\\System32\\Sysprep\\Unattend.xml')) { if (Test-Path -LiteralPath $p) { $t = Get-Content -LiteralPath $p -Raw; $t = [regex]::Replace($t, '<Password>[\\s\\S]*?</Password>', '<Password><Value></Value><PlainText>true</PlainText></Password>'); Set-Content -LiteralPath $p -Value $t -Encoding UTF8 } }\""
        let scrubCmdXml = xmlEscape(scrubCmdRaw)

        return """
        <?xml version="1.0" encoding="utf-8"?>
        <unattend xmlns="urn:schemas-microsoft-com:unattend">
          <settings pass="specialize">
            <component name="Microsoft-Windows-International-Core" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
              <InputLocale>\(inputLocale)</InputLocale>
              <SystemLocale>\(locale)</SystemLocale>
              <UserLocale>\(locale)</UserLocale>\(uiLangLine)
            </component>
            <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
              <ComputerName>\(computer)</ComputerName>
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
        \(bitLockerRunSync)
              </RunSynchronous>
            </component>
          </settings>
          <settings pass="oobeSystem">
            <component name="Microsoft-Windows-International-Core" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
              <InputLocale>\(inputLocale)</InputLocale>
              <SystemLocale>\(locale)</SystemLocale>
              <UserLocale>\(locale)</UserLocale>\(uiLangLine)
            </component>
            <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
              <OOBE>
                <HideEULAPage>true</HideEULAPage>
                <HideLocalAccountScreen>true</HideLocalAccountScreen>
                <HideOEMRegistrationScreen>true</HideOEMRegistrationScreen>
                <HideOnlineAccountScreens>true</HideOnlineAccountScreens>
                <HideWirelessSetupInOOBE>true</HideWirelessSetupInOOBE>
                <ProtectYourPC>3</ProtectYourPC>
              </OOBE>
              <UserAccounts>
                <LocalAccounts>
                  <LocalAccount wcm:action="add">
                    <Name>\(user)</Name>
                    <DisplayName>\(display)</DisplayName>
                    <Group>Administrators</Group>
                    <Password>
                      <Value>\(passwordXmlValue)</Value>
                      <PlainText>\(passwordPlainTextFlag)</PlainText>
                    </Password>
                  </LocalAccount>
                </LocalAccounts>
              </UserAccounts>
              <AutoLogon>
                <Enabled>true</Enabled>
                <LogonCount>1</LogonCount>
                <Username>\(user)</Username>
                <Password>
                  <Value>\(passwordXmlValue)</Value>
                  <PlainText>\(passwordPlainTextFlag)</PlainText>
                </Password>
              </AutoLogon>
              <FirstLogonCommands>
                <SynchronousCommand wcm:action="add">
                  <Order>1</Order>
                  <CommandLine>\(xmlEscape(bootGuardCmd))</CommandLine>
                  <Description>Install AsiWinBootGuard Windows Update protection (online + profile-aware)</Description>
                </SynchronousCommand>
                <SynchronousCommand wcm:action="add">
                  <Order>2</Order>
                  <CommandLine>cmd.exe /c if exist C:\\AsiWin\\AppleMediaMft.dll regsvr32.exe /s C:\\AsiWin\\AppleMediaMft.dll</CommandLine>
                  <Description>Register AppleMediaMft.dll Media Foundation COM MFT (DCH)</Description>
                </SynchronousCommand>
                <SynchronousCommand wcm:action="add">
                  <Order>3</Order>
                  <CommandLine>powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\\AsiWin\\\(healthServiceScriptFileName)</CommandLine>
                  <Description>Verify core drivers, BCD profile, EL2 vault, confirm A/B slot and emit post-OOBE completion marker</Description>
                </SynchronousCommand>
                <SynchronousCommand wcm:action="add">
                  <Order>4</Order>
                  <CommandLine>\(scrubCmdXml)</CommandLine>
                  <Description>Scrub Unattend.xml password traces after OOBE completion</Description>
                </SynchronousCommand>
              </FirstLogonCommands>
            </component>
          </settings>
        </unattend>
        """
    }

    // MARK: - Unified SetupComplete.cmd (Used identically by BOTH .ps1 and .cmd Phase-2 deployers!)

    public static func renderSetupCompleteCmd(manifest: AsiWinDeployManifest) -> String {
        var lines: [String] = [
            "@echo off",
            "REM AsiWin Unified SetupComplete.cmd (Profile: \(manifest.bootProfile.rawValue), WHQL=\(manifest.whqlSigned ? "1" : "0"))",
            "reg.exe add \"HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\OOBE\" /v BypassNRO /t REG_DWORD /d 1 /f >nul 2>&1",
            "reg.exe add \"HKLM\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Power\" /v HiberbootEnabled /t REG_DWORD /d 0 /f >nul 2>&1",
            "powercfg.exe /h off >nul 2>&1"
        ]
        if manifest.bitLockerPolicy == .disabledPreventAutoEncrypt {
            lines.append("reg.exe add \"HKLM\\SYSTEM\\CurrentControlSet\\Control\\BitLocker\" /v PreventDeviceEncryption /t REG_DWORD /d 1 /f >nul 2>&1")
        }
        if !manifest.whqlSigned {
            lines.append("if exist \"C:\\AsiWin\\AsiWinTestCert.cer\" certutil.exe -addstore -f ROOT \"C:\\AsiWin\\AsiWinTestCert.cer\" >nul 2>&1")
            lines.append("if exist \"C:\\AsiWin\\AsiWinTestCert.cer\" certutil.exe -addstore -f TrustedPublisher \"C:\\AsiWin\\AsiWinTestCert.cer\" >nul 2>&1")
        }
        lines.append("if exist \"C:\\AsiWin\\AppleMediaMft.dll\" regsvr32.exe /s \"C:\\AsiWin\\AppleMediaMft.dll\"")
        return lines.joined(separator: "\r\n") + "\r\n"
    }

    // MARK: - AsiWinHealthSvc.ps1 (Post-OOBE Driver/ICD/BCD/Vault Verification + A/B Slot Confirmation + Gated Reclaim Marker)

    public static func renderHealthServiceScript(
        manifest: AsiWinDeployManifest,
        state: StagingInstallState? = nil
    ) -> String {
        let expectedProfile = manifest.bootProfile.rawValue
        let expectedHvType = manifest.bootProfile == .securityDevNV2 ? 1 : 0
        let expectedWinEspGuid = normalizeGuid(manifest.winEspPartitionGuid)
        let expectedTmpGuid = normalizeGuid(manifest.asiWinTmpPartitionGuid)
        let expectedVaultGuid = manifest.el2VaultPartitionGuid.map { normalizeGuid($0) } ?? ""
        let expectedWin11Guid = normalizeGuid(manifest.win11PartitionGuid)
        let apfsStore = state?.apfsPhysicalStore ?? "disk0s2"
        let winFlagsHex = manifest.winFlagsHex

        return """
        #Requires -Version 5.1
        <#
        .SYNOPSIS
            AsiWin Post-OOBE Health Verification & A/B Boot Slot Confirmation Service (AsiWinHealthSvc.ps1)
            Verifies core Apple Silicon drivers, single-entry Vulkan ICD, BCD profile match, and ASIWIN_EL2_VAULT integrity.
            ONLY ON PASS: marks active A/B slot confirmed_good=true in WINESP:\\EFI\\ASIWIN\\boot_slots.json,
            invokes BOOT_HEALTHY (HVC 0xC6000042 via asiwin_diag.exe), and writes ASIWIN_INSTALL_COMPLETE.json + install_complete.flag!
        #>
        $ErrorActionPreference = "Continue"

        function Normalize-Guid([string]$Raw) {
            if (-not $Raw) { return "" }
            return ($Raw.Trim().Trim('{', '}').ToUpperInvariant())
        }

        $expectedProfile = "\(expectedProfile)"
        $expectedHvType = \(expectedHvType)
        $expectedWinEspGuid = "\(expectedWinEspGuid)"
        $expectedTmpGuid = "\(expectedTmpGuid)"
        $expectedVaultGuid = "\(expectedVaultGuid)"
        $expectedWin11Guid = "\(expectedWin11Guid)"
        $winFlagsHex = "\(winFlagsHex)"
        $apfsStore = "\(apfsStore)"
        $vaultTypeGuid = "\(PartitionPlan.el2VaultGptTypeGuid)"

        New-Item -ItemType Directory -Path "C:\\AsiWin" -Force | Out-Null
        $checks = @()
        $allPassed = $true

        function Add-Check([string]$Id, [bool]$Passed, [string]$Detail) {
            $script:checks += [ordered]@{
                id = $Id
                passed = $Passed
                detail = $Detail
            }
            if (-not $Passed) { $script:allPassed = $false }
        }

        # 1. Core Drivers Check (AppleAns, AppleInput, Display, MSFT0101 fTPM)
        try {
            $sysDrivers = Get-CimInstance -ClassName Win32_SystemDriver -ErrorAction SilentlyContinue
            $pnpDevices = Get-CimInstance -ClassName Win32_PnPEntity -ErrorAction SilentlyContinue
            $ansOk = [bool]($sysDrivers | Where-Object { $_.Name -match '^AppleAns' })
            $inputOk = [bool]($sysDrivers | Where-Object { $_.Name -match '^AppleInput' }) -or
                       [bool]($pnpDevices | Where-Object { $_.DeviceID -match 'ACPI\\\\APPL04' -or $_.Name -match 'Apple.*(Keyboard|Trackpad|HID|Input)' })
            $displayOk = [bool]($pnpDevices | Where-Object { $_.PNPClass -eq 'Display' -and $_.ConfigManagerErrorCode -eq 0 })
            $tpmOk = [bool]($pnpDevices | Where-Object { $_.DeviceID -match 'MSFT0101' -or $_.PNPClass -eq 'SecurityDevices' }) -or
                     [bool](Get-Service -Name 'TBS' -ErrorAction SilentlyContinue)
            Add-Check "driver_appleans" $ansOk $(if ($ansOk) { "AppleAns NVMe service registered" } else { "AppleAns NVMe service not found" })
            Add-Check "driver_appleinput" $inputOk $(if ($inputOk) { "AppleInput HID present" } else { "AppleInput HID missing" })
            Add-Check "driver_display" $displayOk $(if ($displayOk) { "Display adapter active (ErrorCode=0)" } else { "Display adapter error or missing" })
            Add-Check "driver_ftpm_msft0101" $tpmOk $(if ($tpmOk) { "MSFT0101 fTPM / TBS available" } else { "MSFT0101 fTPM not detected" })
        } catch {
            Add-Check "core_drivers" $false "Exception inspecting drivers: $($_.Exception.Message)"
        }

        # 2. Single-Entry Khronos Vulkan ICD Invariant
        try {
            $vkPath = "HKLM:\\SOFTWARE\\Khronos\\Vulkan\\Drivers"
            if (Test-Path -LiteralPath $vkPath) {
                $props = (Get-ItemProperty -LiteralPath $vkPath).PSObject.Properties | Where-Object {
                    $_.Name -notlike "PS*" -and $_.Value -eq 0
                }
                $enabledCount = @($props).Count
                $vkOk = ($enabledCount -le 1)
                Add-Check "vulkan_icd_single_entry" $vkOk "Enabled Khronos Vulkan ICD entries: $enabledCount"
            } else {
                Add-Check "vulkan_icd_single_entry" $true "Khronos Vulkan ICD key absent (0 entries)"
            }
        } catch {
            Add-Check "vulkan_icd_single_entry" $false "Exception checking Vulkan ICD: $($_.Exception.Message)"
        }

        # 3. Locale-Independent BCD Profile Match (HKLM:\\BCD00000000 element 250000f0 = hypervisorlaunchtype)
        try {
            $bcdObjectsRoot = "HKLM:\\BCD00000000\\Objects"
            $bcdMatched = $false
            $bcdDetail = "BCD registry key not readable"
            if (Test-Path -LiteralPath $bcdObjectsRoot) {
                $bootMgr = Get-ItemProperty -LiteralPath "$bcdObjectsRoot\\{9dea862c-5cdd-4e70-acc1-f32b344d4795}\\Elements\\23000003" -ErrorAction SilentlyContinue
                $defaultGuid = $bootMgr.Element
                if ($defaultGuid) {
                    $hvElemPath = "$bcdObjectsRoot\\$defaultGuid\\Elements\\250000f0"
                    if (Test-Path -LiteralPath $hvElemPath) {
                        $rawBytes = (Get-ItemProperty -LiteralPath $hvElemPath -Name Element -ErrorAction SilentlyContinue).Element
                        $actualHv = if ($rawBytes -is [byte[]] -and $rawBytes.Length -ge 1) { [int]$rawBytes[0] } else { [int]$rawBytes }
                        $bcdMatched = ($actualHv -eq $expectedHvType)
                        $bcdDetail = "profile=$expectedProfile default=$defaultGuid hypervisorlaunchtype=$actualHv (expected $expectedHvType)"
                    } else {
                        # Absent 250000f0 defaults to off (0) on AsiWin
                        $bcdMatched = ($expectedHvType -eq 0)
                        $bcdDetail = "profile=$expectedProfile default=$defaultGuid element 250000f0 absent (effective 0, expected $expectedHvType)"
                    }
                }
            }
            Add-Check "bcd_profile_match" $bcdMatched $bcdDetail
        } catch {
            Add-Check "bcd_profile_match" $false "Exception checking BCD registry: $($_.Exception.Message)"
        }

        # 4. ASIWIN_EL2_VAULT Partition Untouched (No Drive Letter, Raw / Unformatted)
        try {
            $allParts = Get-Partition -ErrorAction SilentlyContinue
            $vaultPart = $allParts | Where-Object {
                (Normalize-Guid $_.GptType) -eq $vaultTypeGuid -or
                ($expectedVaultGuid -and (Normalize-Guid $_.Guid) -eq $expectedVaultGuid)
            } | Select-Object -First 1
            if ($vaultPart) {
                $noLetter = [string]::IsNullOrWhiteSpace([string]$vaultPart.DriveLetter) -or ([int][char]$vaultPart.DriveLetter -eq 0)
                Add-Check "el2_vault_intact" $noLetter $(if ($noLetter) { "ASIWIN_EL2_VAULT present and raw/unmounted (Disk $($vaultPart.DiskNumber) Part $($vaultPart.PartitionNumber))" } else { "ASIWIN_EL2_VAULT unexpectedly assigned drive letter $($vaultPart.DriveLetter)" })
            } elseif (-not $expectedVaultGuid) {
                Add-Check "el2_vault_intact" $true "EL2 vault provisioning disabled by installer options"
            } else {
                Add-Check "el2_vault_intact" $false "Expected ASIWIN_EL2_VAULT partition ($expectedVaultGuid) not found"
            }
        } catch {
            Add-Check "el2_vault_intact" $false "Exception checking ASIWIN_EL2_VAULT: $($_.Exception.Message)"
        }

        # Write C:\\AsiWin\\health_report.json unconditionally
        $report = [ordered]@{
            schemaVersion = 3
            timestampUTC = (Get-Date).ToUniversalTime().ToString("o")
            bootProfile = $expectedProfile
            winFlagsHex = $winFlagsHex
            passed = $allPassed
            checks = $checks
        }
        $reportJson = $report | ConvertTo-Json -Depth 5
        Set-Content -LiteralPath "C:\\AsiWin\\health_report.json" -Value $reportJson -Encoding UTF8

        if (-not $allPassed) {
            Write-Error "[AsiWinHealthSvc] Health checks FAILED! Keeping ASIWIN_TMP intact and leaving A/B slot unconfirmed."
            exit 1
        }

        # PASS ONLY: Confirm A/B boot slot in WINESP:\\EFI\\ASIWIN\\boot_slots.json + call BOOT_HEALTHY (HVC 0xC6000042)
        $mountedTempLetter = $null
        $espDrive = $null
        try {
            $espPart = Get-Partition -ErrorAction SilentlyContinue | Where-Object {
                (Normalize-Guid $_.Guid) -eq $expectedWinEspGuid
            } | Select-Object -First 1
            if (-not $espPart) {
                $espVol = Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.FileSystemLabel -eq 'WINESP' } | Select-Object -First 1
                if ($espVol -and $espVol.DriveLetter) { $espDrive = "$($espVol.DriveLetter):" }
            } elseif ($espPart.DriveLetter -and [int][char]$espPart.DriveLetter -ne 0) {
                $espDrive = "$($espPart.DriveLetter):"
            } else {
                $candidateLetter = 'S'
                Set-Partition -DiskNumber $espPart.DiskNumber -PartitionNumber $espPart.PartitionNumber -NewDriveLetter $candidateLetter -ErrorAction SilentlyContinue
                if (Test-Path -LiteralPath "${candidateLetter}:\\") {
                    $espDrive = "${candidateLetter}:"
                    $mountedTempLetter = $candidateLetter
                }
            }

            if ($espDrive) {
                $asiwinEspDir = Join-Path $espDrive "EFI\\ASIWIN"
                New-Item -ItemType Directory -Path $asiwinEspDir -Force | Out-Null
                $slotsPath = Join-Path $asiwinEspDir "\(BootConfigGenerator.bootSlotsFileName)"
                if (Test-Path -LiteralPath $slotsPath) {
                    $slotsObj = Get-Content -LiteralPath $slotsPath -Raw | ConvertFrom-Json
                    $active = if ($slotsObj.active_slot) { $slotsObj.active_slot } else { "A" }
                    if ($active -eq "B" -and $slotsObj.slot_b) {
                        $slotsObj.slot_b.state = "confirmed"
                        $slotsObj.slot_b.confirmed_good = $true
                    } elseif ($slotsObj.slot_a) {
                        $slotsObj.slot_a.state = "confirmed"
                        $slotsObj.slot_a.confirmed_good = $true
                    }
                    $slotsObj.boot_attempts = 0
                    $slotsObj | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $slotsPath -Encoding UTF8
                }
            }

            # Call EL2 BOOT_HEALTHY hypercall (HVC 0xC6000042) via asiwin_diag.exe if staged
            if (Test-Path -LiteralPath "C:\\AsiWin\\asiwin_diag.exe") {
                & "C:\\AsiWin\\asiwin_diag.exe" --boot-healthy 2>&1 | Out-Null
            }

            # Emit post-OOBE completion markers ONLY AFTER health pass!
            $markerPayload = [ordered]@{
                schemaVersion = 3
                completedAtUTC = (Get-Date).ToUniversalTime().ToString("o")
                computerName = $env:COMPUTERNAME
                bootProfile = $expectedProfile
                winFlagsHex = $winFlagsHex
                win11PartitionGuid = $expectedWin11Guid
                winEspPartitionGuid = $expectedWinEspGuid
                asiWinTmpPartitionGuid = $expectedTmpGuid
                el2VaultPartitionGuid = $expectedVaultGuid
                apfsPhysicalStore = $apfsStore
                healthVerified = $true
                status = "completed"
            } | ConvertTo-Json -Depth 4

            $tmpPart = Get-Partition -ErrorAction SilentlyContinue | Where-Object {
                ($expectedTmpGuid -and (Normalize-Guid $_.Guid) -eq $expectedTmpGuid)
            } | Select-Object -First 1
            $tmpDrive = $null
            if ($tmpPart -and $tmpPart.DriveLetter -and [int][char]$tmpPart.DriveLetter -ne 0) {
                $tmpDrive = "$($tmpPart.DriveLetter):"
            } else {
                $tmpVol = Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.FileSystemLabel -eq '\(StagingReclaimManager.stagingVolumeName)' } | Select-Object -First 1
                if ($tmpVol -and $tmpVol.DriveLetter) { $tmpDrive = "$($tmpVol.DriveLetter):" }
            }
            if ($tmpDrive) {
                Set-Content -LiteralPath (Join-Path $tmpDrive "\(StagingReclaimManager.completionMarkerFileName)") -Value $markerPayload -Encoding UTF8
            }
            if ($espDrive) {
                New-Item -ItemType Directory -Path (Join-Path $espDrive "EFI\\ASIWIN") -Force | Out-Null
                Set-Content -LiteralPath (Join-Path $espDrive "EFI\\ASIWIN\\install_complete.flag") -Value $markerPayload -Encoding UTF8
            }
        } finally {
            if ($mountedTempLetter -and $espPart) {
                Remove-PartitionAccessPath -DiskNumber $espPart.DiskNumber -PartitionNumber $espPart.PartitionNumber -AccessPath "${mountedTempLetter}:\\" -ErrorAction SilentlyContinue
            }
        }

        Write-Host "[AsiWinHealthSvc] All checks PASSED; A/B boot slot confirmed and completion marker written."
        exit 0
        """
    }

    // MARK: - Unattended Phase-2 WinPE Deployment Script (asiwin_phase2_deploy.ps1 — Locale-Independent!)

    public static func renderPhase2WinPEDeployScript(manifest: AsiWinDeployManifest) -> String {
        let spbcdPatcherFn = SpecializeXmlPatcher.renderWinPEPowerShellPatcher()
        let hvLaunch = manifest.bootProfile.bcdHypervisorLaunchType
        let vsmLaunch = manifest.bootProfile.bcdVsmLaunchType(whqlSigned: manifest.whqlSigned)
        let testSigningMode = manifest.whqlSigned ? "off" : "on"
        let profileDescTag = manifest.bootProfile == .securityDevNV2 ? "NV2 Security" : "Thin-EL2 Gaming"
        let preventBitLocker = manifest.bitLockerPolicy == .disabledPreventAutoEncrypt ? "1" : "0"
        let whqlFlag = manifest.whqlSigned ? "1" : "0"
        let setupCompleteFallbackLines = renderSetupCompleteCmd(manifest: manifest)
            .replacingOccurrences(of: "\r\n", with: "\n")
            .trimmingCharacters(in: .newlines)

        return """
        #Requires -Version 5.1
        <#
        .SYNOPSIS
            AsiWin Universal Phase-2 WinPE Unattended Native 4Kn NTFS Installer (Schema v3)
            Target: \(manifest.boardModel) (\(manifest.boardId.uppercased()), \(manifest.screenWidth)x\(manifest.screenHeight), \(manifest.speakerCount) speakers, \(String(format: "%.2f", manifest.ramGiB)) GiB guest RAM, profile=\(manifest.bootProfile.rawValue))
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
        # 1. Locate ASIWIN_TMP & Load ASIWIN_DEPLOY.json (Schema v3)
        # ---------------------------------------------------------------------------
        Write-Step "Locating ASIWIN_TMP staging volume and \(deployManifestFileName)..."
        $stagingVol = Get-Volume | Where-Object { $_.FileSystemLabel -eq 'ASIWIN_TMP' } | Select-Object -First 1
        if (-not $stagingVol -or -not $stagingVol.DriveLetter) {
            $stagingVol = Get-Volume | Where-Object { $_.DriveLetter -and (Test-Path -LiteralPath "$($_.DriveLetter):\\\(deployManifestFileName)") } | Select-Object -First 1
        }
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
        $expectedVaultGuid = Normalize-Guid $cfg.el2VaultPartitionGuid
        $bootProfile = if ($cfg.bootProfile) { [string]$cfg.bootProfile } else { "\(manifest.bootProfile.rawValue)" }
        $whqlSigned = if ($null -ne $cfg.whqlSigned) { [bool]$cfg.whqlSigned } else { (\(whqlFlag) -eq 1) }

        if (-not $expectedWin11Guid -or -not $expectedWinEspGuid) {
            throw "FATAL: ASIWIN_DEPLOY.json is missing required GPT Unique Partition GUIDs."
        }
        Write-Step "Manifest OK: board=$($cfg.boardModel) ($($cfg.boardId)) profile=$bootProfile edition=$($cfg.editionIndex) RAM=$($cfg.ramGiB)GiB"
        Write-Step "Expected WIN11 GPT GUID : $expectedWin11Guid"
        Write-Step "Expected WINESP GPT GUID: $expectedWinEspGuid"
        if ($expectedVaultGuid) {
            Write-Step "Protected VAULT GPT GUID: $expectedVaultGuid (NEVER formatted)"
        }

        # ---------------------------------------------------------------------------
        # 2. STRICT GPT Unique Partition GUID Verification BEFORE ANY FORMAT!
        #    Hard-protects Apple APFS, EFI, ASIWIN_TMP, AsiWin Stub, and ASIWIN_EL2_VAULT!
        # ---------------------------------------------------------------------------
        $allParts = Get-Partition
        $win11Part = $allParts | Where-Object { (Normalize-Guid $_.Guid) -eq $expectedWin11Guid } | Select-Object -First 1
        $winEspPart = $allParts | Where-Object { (Normalize-Guid $_.Guid) -eq $expectedWinEspGuid } | Select-Object -First 1

        if (-not $win11Part) {
            throw "SAFETY ABORT: No partition on internal NVMe matches WIN11 GPT Unique Partition GUID $expectedWin11Guid! Refusing to format."
        }
        if (-not $winEspPart) {
            throw "SAFETY ABORT: No partition on internal NVMe matches WINESP GPT Unique Partition GUID $expectedWinEspGuid!"
        }
        $win11TypeGuid = Normalize-Guid $win11Part.GptType
        if ($win11TypeGuid -eq '7C3457EF-0000-11AA-AA11-00306543ECAC' -or
            $win11TypeGuid -eq 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B' -or
            $win11TypeGuid -eq '\(PartitionPlan.el2VaultGptTypeGuid)' -or
            (Normalize-Guid $win11Part.Guid) -eq $expectedTmpGuid -or
            ($expectedVaultGuid -and (Normalize-Guid $win11Part.Guid) -eq $expectedVaultGuid) -or
            ($expectedStubGuid -and (Normalize-Guid $win11Part.Guid) -eq $expectedStubGuid)) {
            throw "SAFETY ABORT: Matched WIN11 partition has protected GPT type ($win11TypeGuid) or protected GUID!"
        }

        Write-Step "Verified WIN11 partition: Disk $($win11Part.DiskNumber) Partition $($win11Part.PartitionNumber) GUID=$($win11Part.Guid)"
        Write-Step "Verified WINESP partition: Disk $($winEspPart.DiskNumber) Partition $($winEspPart.PartitionNumber) GUID=$($winEspPart.Guid)"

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
        # 5. Inject Signed Apple Silicon WDK Drivers + Optional AppleAgxWddm + Borealis UMDs
        #    + Single-Entry Khronos Vulkan ICD + Clean RegistryKey.Dispose() before reg unload!
        # ---------------------------------------------------------------------------
        $driversDir = Join-Path $stageRoot "Drivers"
        $swHive = "W:\\Windows\\System32\\config\\SOFTWARE"
        $sysHive = "W:\\Windows\\System32\\config\\SYSTEM"
        New-Item -ItemType Directory -Path "W:\\AsiWin" -Force | Out-Null

        if (Test-Path -LiteralPath $driversDir) {
            # Strip stray duplicate AppleBt.inf inside AppleWlanBt\\ when standalone AppleBt\\AppleBt.inf exists
            $standaloneBtInf = Join-Path $driversDir "AppleBt\\AppleBt.inf"
            $strayWlanBtInf = Join-Path $driversDir "AppleWlanBt\\AppleBt.inf"
            if ((Test-Path -LiteralPath $standaloneBtInf) -and (Test-Path -LiteralPath $strayWlanBtInf)) {
                Write-Step "Removing stray duplicate AppleWlanBt\\AppleBt.inf before DISM /Recurse..."
                Remove-Item -LiteralPath $strayWlanBtInf -Force -ErrorAction SilentlyContinue
                $strayWlanBtCat = Join-Path $driversDir "AppleWlanBt\\applebt.cat"
                if (Test-Path -LiteralPath $strayWlanBtCat) {
                    Remove-Item -LiteralPath $strayWlanBtCat -Force -ErrorAction SilentlyContinue
                }
            }

            $certPath = Join-Path $driversDir "AsiWinTestCert.cer"
            if ((-not $whqlSigned) -and (Test-Path -LiteralPath $certPath) -and (Test-Path -LiteralPath $swHive)) {
                Copy-Item -LiteralPath $certPath -Destination "W:\\AsiWin\\AsiWinTestCert.cer" -Force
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
                            $createdKey = New-Item -Path $regPath -Force
                            try {
                                Set-ItemProperty -Path $regPath -Name "Blob" -Value $blobBytes -Type Binary
                            } finally {
                                if ($null -ne $createdKey -and ($createdKey -is [System.IDisposable])) {
                                    $createdKey.Dispose()
                                }
                            }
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

            Write-Step "Injecting Apple Silicon ARM64 driver bundles via DISM..."
            & dism.exe /Image:W:\\ /Add-Driver /Driver:"$driversDir" /Recurse /ForceUnsigned
            if ($LASTEXITCODE -ne 0) { throw "dism /Add-Driver failed (rc=$LASTEXITCODE)." }

            $mftDllSrc = Join-Path $driversDir "AppleMedia\\AppleMediaMft.dll"
            if (Test-Path -LiteralPath $mftDllSrc) {
                Write-Step "Staging AppleMediaMft.dll -> W:\\AsiWin\\AppleMediaMft.dll..."
                Copy-Item -LiteralPath $mftDllSrc -Destination "W:\\AsiWin\\AppleMediaMft.dll" -Force
            }
        }

        # Optional Borealis WDDM 3D driver (AppleAgxWddm)
        $wddmDir = Join-Path $stageRoot "AppleAgxWddm"
        if (-not (Test-Path -LiteralPath $wddmDir)) {
            $wddmDir = Join-Path $driversDir "AppleAgxWddm"
        }
        if ((Test-Path -LiteralPath $wddmDir) -and (Test-Path -LiteralPath (Join-Path $wddmDir "AppleAgxWddm.inf"))) {
            Write-Step "Injecting optional Borealis WDDM 3D driver (AppleAgxWddm.inf) via DISM..."
            & dism.exe /Image:W:\\ /Add-Driver /Driver:"$wddmDir" /ForceUnsigned
            if ($LASTEXITCODE -ne 0) { Write-Warning "Optional AppleAgxWddm DISM injection returned rc=$LASTEXITCODE" }
        }

        # Borealis UMDs + Legacy AppleAgxVk + Single-Entry Khronos Vulkan ICD
        $activeVulkanIcdJsonPath = $null
        $borealisDir = Join-Path $stageRoot "BorealisUMD"
        if (-not (Test-Path -LiteralPath $borealisDir)) {
            $borealisDir = Join-Path $driversDir "BorealisUMD"
        }
        if (Test-Path -LiteralPath $borealisDir) {
            Write-Step "Staging Borealis UMDs..."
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
                    $vkKey = New-Item -Path $vkDriversReg -Force
                    try {
                        foreach ($staleIcd in @("C:\\Windows\\System32\\asahi_d3dkmt_icd.json", "C:\\Windows\\System32\\apple_agx_icd.json")) {
                            Remove-ItemProperty -Path $vkDriversReg -Name $staleIcd -ErrorAction SilentlyContinue
                        }
                        New-ItemProperty -Path $vkDriversReg -Name $activeVulkanIcdJsonPath -Value 0 -PropertyType DWord -Force | Out-Null
                    } finally {
                        if ($null -ne $vkKey -and ($vkKey -is [System.IDisposable])) {
                            $vkKey.Dispose()
                        }
                    }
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

        # Offline SYSTEM hive hardening: HiberbootEnabled=0, PreventDeviceEncryption, AllowUpgradesWithUnsupportedTPMOrCPU, DeviceGuard off on Tier-B
        if (Test-Path -LiteralPath $sysHive) {
            Write-Step "Applying offline SYSTEM hive hardening (HiberbootEnabled=0, BitLocker policy, DeviceGuard)..."
            $sysKey = "HKLM\\ASIWIN_OFFLINE_SYS"
            & reg.exe load $sysKey $sysHive | Out-Null
            if ($LASTEXITCODE -eq 0) {
                try {
                    & reg.exe add "$sysKey\\ControlSet001\\Control\\Session Manager\\Power" /v HiberbootEnabled /t REG_DWORD /d 0 /f | Out-Null
                    & reg.exe add "$sysKey\\Setup\\MoSetup" /v AllowUpgradesWithUnsupportedTPMOrCPU /t REG_DWORD /d 1 /f | Out-Null
                    if (\(preventBitLocker) -eq 1) {
                        & reg.exe add "$sysKey\\ControlSet001\\Control\\BitLocker" /v PreventDeviceEncryption /t REG_DWORD /d 1 /f | Out-Null
                    }
                    if (-not $whqlSigned) {
                        & reg.exe add "$sysKey\\ControlSet001\\Control\\DeviceGuard" /v EnableVirtualizationBasedSecurity /t REG_DWORD /d 0 /f | Out-Null
                        & reg.exe add "$sysKey\\ControlSet001\\Control\\DeviceGuard\\Scenarios\\HypervisorEnforcedCodeIntegrity" /v Enabled /t REG_DWORD /d 0 /f | Out-Null
                    }
                } finally {
                    for ($a = 1; $a -le 6; $a++) {
                        [GC]::Collect()
                        [GC]::WaitForPendingFinalizers()
                        Start-Sleep -Milliseconds (200 * $a)
                        & reg.exe unload $sysKey 2>&1 | Out-Null
                        if ($LASTEXITCODE -eq 0) { break }
                    }
                }
            }
        }

        # ---------------------------------------------------------------------------
        # 6. Copy Local Host-Extracted vendorfw (Wi-Fi / BT / MTP / ISP + M4 ISP Aliases)
        # ---------------------------------------------------------------------------
        $fwDir = Join-Path $stageRoot "Firmware"
        if (Test-Path -LiteralPath $fwDir) {
            Write-Step "Copying local vendorfw (brcm + AppleFirmware + M4 ISP aliases) into W:\\Windows\\System32\\drivers..."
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
                if (Test-Path -LiteralPath $ispDirDst) {
                    $ispAliasPairs = @(
                        @("isp-setfile-j415.bin", "isp-setfile-j413.bin"),
                        @("isp-setfile-j413.bin", "isp-setfile-j415.bin"),
                        @("isp-setfile-j613.bin", "isp-setfile-j713.bin"),
                        @("isp-setfile-j713.bin", "isp-setfile-j613.bin"),
                        @("isp-setfile-j615.bin", "isp-setfile-j715.bin"),
                        @("isp-setfile-j715.bin", "isp-setfile-j615.bin"),
                        @("isp-setfile-j614.bin", "isp-setfile-j616.bin"),
                        @("isp-setfile-j616.bin", "isp-setfile-j614.bin")
                    )
                    foreach ($pair in $ispAliasPairs) {
                        $srcAlias = Join-Path $ispDirDst $pair[0]
                        $dstAlias = Join-Path $ispDirDst $pair[1]
                        if ((Test-Path -LiteralPath $srcAlias) -and (-not (Test-Path -LiteralPath $dstAlias))) {
                            Copy-Item -LiteralPath $srcAlias -Destination $dstAlias -Force
                        }
                    }
                }
            }
            New-Item -ItemType Directory -Path "W:\\AsiWin\\Firmware" -Force | Out-Null
            Copy-Item -Path (Join-Path $fwDir "*") -Destination "W:\\AsiWin\\Firmware" -Recurse -Force
        }

        # ---------------------------------------------------------------------------
        # 7. Stage Unattend.xml, Unified SetupComplete.cmd, AsiWinHealthSvc.ps1, BootGuard & Tools
        # ---------------------------------------------------------------------------
        Write-Step "Configuring FinishSetup / Unattend.xml, SetupComplete.cmd, AsiWinHealthSvc.ps1 and AsiWinBootGuard..."
        New-Item -ItemType Directory -Path "W:\\Windows\\Panther" -Force | Out-Null
        New-Item -ItemType Directory -Path "W:\\Windows\\Setup\\Scripts" -Force | Out-Null
        New-Item -ItemType Directory -Path "W:\\AsiWin" -Force | Out-Null

        $unattendSrc = Join-Path $stageRoot "\(unattendXmlFileName)"
        if (Test-Path -LiteralPath $unattendSrc) {
            Copy-Item -LiteralPath $unattendSrc -Destination "W:\\Windows\\Panther\\Unattend.xml" -Force
        }
        $setupCompleteSrc = Join-Path $stageRoot "\(setupCompleteCmdFileName)"
        if (Test-Path -LiteralPath $setupCompleteSrc) {
            Copy-Item -LiteralPath $setupCompleteSrc -Destination "W:\\Windows\\Setup\\Scripts\\SetupComplete.cmd" -Force
        } else {
            $fallbackSetupComplete = @"
        \(setupCompleteFallbackLines)
        "@
            Set-Content -LiteralPath "W:\\Windows\\Setup\\Scripts\\SetupComplete.cmd" -Value $fallbackSetupComplete -Encoding ASCII
        }
        $healthSvcSrc = Join-Path $stageRoot "\(healthServiceScriptFileName)"
        if (Test-Path -LiteralPath $healthSvcSrc) {
            Copy-Item -LiteralPath $healthSvcSrc -Destination "W:\\AsiWin\\\(healthServiceScriptFileName)" -Force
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
        # 8. Build 5-Entry Profile-Aware UEFI BCD on WINESP (incl. {asiwin-thin-el2} fallback!)
        # ---------------------------------------------------------------------------
        Write-Step "Creating 5-entry profile-aware UEFI BCD on WINESP (S:\\EFI\\Microsoft\\Boot\\BCD, profile=$bootProfile)..."
        & bcdboot.exe W:\\Windows /s S: /f UEFI
        if ($LASTEXITCODE -ne 0) { throw "bcdboot failed (rc=$LASTEXITCODE)." }

        $bcdStore = "S:\\EFI\\Microsoft\\Boot\\BCD"
        # Entry 1: Profile-Configured {default}
        & bcdedit.exe /store $bcdStore /set "{default}" description "Windows 11 ARM64 (AsiWin \(profileDescTag))"
        & bcdedit.exe /store $bcdStore /set "{default}" hypervisorlaunchtype \(hvLaunch)
        & bcdedit.exe /store $bcdStore /set "{default}" vsmlaunchtype \(vsmLaunch)
        & bcdedit.exe /store $bcdStore /set "{default}" testsigning \(testSigningMode)
        & bcdedit.exe /store $bcdStore /set "{default}" nointegritychecks \(testSigningMode)
        & bcdedit.exe /store $bcdStore /set "{default}" recoveryenabled no
        & bcdedit.exe /store $bcdStore /set "{default}" bootmenupolicy Standard
        & bcdedit.exe /store $bcdStore /set "{default}" bootlog no
        & bcdedit.exe /store $bcdStore /set "{default}" sos no
        & bcdedit.exe /store $bcdStore /set "{bootmgr}" displaybootmenu no
        & bcdedit.exe /store $bcdStore /set "{bootmgr}" timeout 0

        # Mirror ASIBOOT0 payload to S:\\m1n1\\boot.bin for cable-free m1n1-dev chainloading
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
            & bcdedit.exe /store $bcdStore /set $safeGuid hypervisorlaunchtype off
            & bcdedit.exe /store $bcdStore /set $safeGuid vsmlaunchtype off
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

        # Entry 4: Diagnostics + EMS {asiwin-diag}
        $diagOut = (& bcdedit.exe /store $bcdStore /copy "{default}" /d "Windows 11 ARM64 (AsiWin Diagnostics + EMS)") -join "`n"
        if ($diagOut -match '(\\{[0-9a-fA-F-]+\\})') {
            $diagGuid = $Matches[1]
            & bcdedit.exe /store $bcdStore /set $diagGuid ems on
            & bcdedit.exe /store $bcdStore /set $diagGuid bootlog yes
            & bcdedit.exe /store $bcdStore /set $diagGuid sos on
        }

        # Entry 5: Guaranteed Thin-EL2 Fallback {asiwin-thin-el2} (hypervisorlaunchtype=off, vsmlaunchtype=off)
        $thinOut = (& bcdedit.exe /store $bcdStore /copy "{default}" /d "Windows 11 ARM64 (AsiWin Thin-EL2 Fallback)") -join "`n"
        if ($thinOut -match '(\\{[0-9a-fA-F-]+\\})') {
            $thinGuid = $Matches[1]
            & bcdedit.exe /store $bcdStore /set $thinGuid hypervisorlaunchtype off
            & bcdedit.exe /store $bcdStore /set $thinGuid vsmlaunchtype off
            & bcdedit.exe /store $bcdStore /displayorder $thinGuid /addlast
            Write-Step "Registered guaranteed fallback BCD entry {asiwin-thin-el2}: $thinGuid"
        }

        # Run offline harden_windows_update.ps1 if staged
        if (Test-Path -LiteralPath "W:\\AsiWin\\harden_windows_update.ps1") {
            Write-Step "Applying offline AsiWinBootGuard (harden_windows_update.ps1 -OfflineRoot W:\\ -BcdStore $bcdStore -BootProfile $bootProfile)..."
            try {
                $bgText = Get-Content -LiteralPath "W:\\AsiWin\\harden_windows_update.ps1" -Raw -ErrorAction SilentlyContinue
                if ($bgText -match '-BootProfile') {
                    & "W:\\AsiWin\\harden_windows_update.ps1" -OfflineRoot "W:\\" -BcdStore $bcdStore -BootProfile $bootProfile
                } else {
                    & "W:\\AsiWin\\harden_windows_update.ps1" -OfflineRoot "W:\\" -BcdStore $bcdStore
                }
            } catch {
                Write-Warning "Offline harden_windows_update.ps1 returned warning: $($_.Exception.Message)"
            }
        }

        # ---------------------------------------------------------------------------
        # 9. Locale-Independent 4Kn NTFS Volume Cleanliness Verification
        #    (ZERO English text parsing — uses Win32_Volume.DirtyBitSet + exit codes!)
        # ---------------------------------------------------------------------------
        Write-Step "Running chkdsk W: /f /x and verifying NTFS dirty bit via CIM/exit codes..."
        & chkdsk.exe W: /f /x
        if ($LASTEXITCODE -ne 0) { throw "chkdsk W: /f /x reported filesystem errors (rc=$LASTEXITCODE)." }
        $winVolCim = Get-CimInstance -ClassName Win32_Volume -Filter "DriveLetter='W:'" -ErrorAction SilentlyContinue
        if ($null -ne $winVolCim -and $winVolCim.DirtyBitSet -eq $true) {
            throw "FATAL: WIN11 NTFS volume W: still has DirtyBitSet=true after chkdsk!"
        }
        & fsutil.exe dirty query W: | Out-Null
        if ($LASTEXITCODE -ne 0) {
            throw "FATAL: fsutil dirty query W: failed (rc=$LASTEXITCODE)."
        }

        # ---------------------------------------------------------------------------
        # 10. Write Phase-2 Diagnostic Marker & Reboot Cleanly into Windows 11 OOBE
        #     (NOTE: Does NOT trigger macOS ASIWIN_TMP reclaim — reclaim waits for AsiWinHealthSvc.ps1!)
        # ---------------------------------------------------------------------------
        $phase2Marker = @{
            schemaVersion = 3
            completedAtUTC = (Get-Date).ToUniversalTime().ToString("o")
            bootProfile = $bootProfile
            win11PartitionGuid = $expectedWin11Guid
            winEspPartitionGuid = $expectedWinEspGuid
            asiWinTmpPartitionGuid = $expectedTmpGuid
            el2VaultPartitionGuid = $expectedVaultGuid
            boardModel = $cfg.boardModel
            status = "phase2_deployed"
        } | ConvertTo-Json -Depth 3
        Set-Content -Path (Join-Path $stageDrive "\(phase2CompletionMarkerFileName)") -Value $phase2Marker -Encoding UTF8
        New-Item -ItemType Directory -Path "S:\\EFI\\ASIWIN" -Force | Out-Null
        Set-Content -Path "S:\\EFI\\ASIWIN\\phase2_complete.flag" -Value $phase2Marker -Encoding UTF8

        Write-Step "Phase-2 deployment COMPLETE! Rebooting cleanly into Windows 11 ARM64..."
        & wpeutil.exe reboot
        """
    }

    // MARK: - Pure-WinPE Native CMD Phase-2 Deployer (asiwin_phase2_deploy.cmd — 100% Locale-Independent, ZERO PowerShell, lint_winpe_cmd.py clean!)

    private static func sanitizeCmdValue(_ raw: String) -> String {
        let forbidden: Set<Character> = ["&", "|", "<", ">", "%", "!", "^", "\"", "\r", "\n", "(", ")"]
        return String(raw.filter { $0.isASCII && !forbidden.contains($0) })
    }

    public static func renderPhase2WinPEDeployCmd(manifest: AsiWinDeployManifest) -> String {
        let win11Guid = sanitizeCmdValue(normalizeGuid(manifest.win11PartitionGuid))
        let winEspGuid = sanitizeCmdValue(normalizeGuid(manifest.winEspPartitionGuid))
        let tmpGuid = sanitizeCmdValue(normalizeGuid(manifest.asiWinTmpPartitionGuid))
        let stubGuid = sanitizeCmdValue(manifest.asiWinStubPartitionGuid.map { normalizeGuid($0) } ?? "")
        let vaultGuid = sanitizeCmdValue(manifest.el2VaultPartitionGuid.map { normalizeGuid($0) } ?? "")
        let boardModel = sanitizeCmdValue(manifest.boardModel)
        let boardId = sanitizeCmdValue(manifest.boardId)
        let editionIndex = max(1, manifest.editionIndex)
        let imageRelPath = sanitizeCmdValue(manifest.imageRelativePath.replacingOccurrences(of: "/", with: "\\"))
        let bootBinName = sanitizeCmdValue(manifest.bootBinName)
        let bootProfile = sanitizeCmdValue(manifest.bootProfile.rawValue)
        let hvLaunch = sanitizeCmdValue(manifest.bootProfile.bcdHypervisorLaunchType)
        let vsmLaunch = sanitizeCmdValue(manifest.bootProfile.bcdVsmLaunchType(whqlSigned: manifest.whqlSigned))
        let testSigningMode = manifest.whqlSigned ? "off" : "on"
        let whqlFlag = manifest.whqlSigned ? "1" : "0"
        let preventBitLocker = manifest.bitLockerPolicy == .disabledPreventAutoEncrypt ? "1" : "0"
        let profileDescTag = manifest.bootProfile == .securityDevNV2 ? "NV2 Security" : "Thin-EL2 Gaming"
        let ramStr = String(format: "%.2f", manifest.ramGiB)

        let script = """
        @echo off
        setlocal enabledelayedexpansion

        REM ============================================================================
        REM AsiWin Universal Phase-2 Pure-WinPE Unattended Native 4Kn NTFS Installer
        REM Target: \(boardModel) [\(boardId.uppercased()), \(manifest.screenWidth)x\(manifest.screenHeight), \(manifest.speakerCount) speakers, \(ramStr) GiB guest RAM, profile=\(bootProfile)]
        REM 100% Locale-Independent Pure CMD - Native WinPE System32 tools only, zero English string parsing!
        REM ============================================================================

        echo ========================================================================
        echo  AsiWin Phase-2 Pure-WinPE Unattended Windows 11 ARM64 Deployer
        echo ========================================================================

        REM Baked-in manifest constants from Swift generation time;
        REM live GPT Unique Partition GUIDs are patched in at staging time right after Stage 2
        set "EXPECTED_WIN11_GUID=\(win11Guid)"
        set "EXPECTED_WINESP_GUID=\(winEspGuid)"
        set "EXPECTED_TMP_GUID=\(tmpGuid)"
        set "EXPECTED_STUB_GUID=\(stubGuid)"
        set "EXPECTED_VAULT_GUID=\(vaultGuid)"
        set "BOARD_MODEL=\(boardModel)"
        set "BOARD_ID=\(boardId)"
        set "BOOT_PROFILE=\(bootProfile)"
        set "HV_LAUNCH=\(hvLaunch)"
        set "VSM_LAUNCH=\(vsmLaunch)"
        set "TESTSIGN_MODE=\(testSigningMode)"
        set "WHQL_SIGNED=\(whqlFlag)"
        set "PREVENT_BITLOCKER=\(preventBitLocker)"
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
        echo [AsiWin-Phase2] Target config : board=%BOARD_MODEL% [%BOARD_ID%] profile=%BOOT_PROFILE% edition=%EDITION_INDEX% image=%IMAGE_REL_PATH%
        echo [AsiWin-Phase2] Expected WIN11 GPT GUID : %EXPECTED_WIN11_GUID%
        echo [AsiWin-Phase2] Expected WINESP GPT GUID: %EXPECTED_WINESP_GUID%
        if defined EXPECTED_VAULT_GUID echo [AsiWin-Phase2] Protected VAULT GUID    : %EXPECTED_VAULT_GUID%

        if /I "%STAGE_DRV%"=="W:" (
            echo [AsiWin-Phase2] SAFETY ABORT: Staging volume is mounted at W:; refusing to reassign W:.
            goto :fail
        )
        if /I "%STAGE_DRV%"=="S:" (
            echo [AsiWin-Phase2] SAFETY ABORT: Staging volume is mounted at S:; refusing to reassign S:.
            goto :fail
        )

        REM ----------------------------------------------------------------------------
        REM 2. Locale-Independent GPT Partition Type & Label Verification via diskpart
        REM    NEVER parses English words [Disk/Partition/Type/Volume];
        REM    hard-protects APFS, iSCPreboot, Recovery, HFS+, ASIWIN_TMP, and ASIWIN_EL2_VAULT!
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 2/9: Scanning GPT partitions [locale-independent]...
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

        for /f "usebackq tokens=1,2,3" %%A in ("X:\\asiwin_dp_disks_out.txt") do (
            if not "%%C"=="" (
                call :is_uint "%%B" IS_DISK_NUM
                if "!IS_DISK_NUM!"=="1" (
                    set "_FIRST_TOK=%%A"
                    if not "!_FIRST_TOK:~0,1!"=="-" (
                        call :scan_disk %%B
                    )
                )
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

        REM Final pre-format locale-independent re-verification of WIN11 GPT type and label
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
        call :extract_first_guid "X:\\asiwin_dp_recheck_out.txt" RECHECK_TYPE
        if /I not "%RECHECK_TYPE%"=="EBD0A0A2-B9E5-4433-87C0-68B6B72699C7" (
            echo [AsiWin-Phase2] SAFETY ABORT: Pre-format recheck failed - target GPT type is %RECHECK_TYPE%, not Microsoft Basic Data!
            goto :fail
        )
        set "RECHECK_LABEL_OK=0"
        for /f "usebackq tokens=1,2,3,4,5" %%A in ("X:\\asiwin_dp_recheck_out.txt") do (
            if "%%A"=="*" (
                call :is_uint "%%C" RC_VOL_NUM
                if "!RC_VOL_NUM!"=="1" (
                    if /I "%%D"=="WIN11" set "RECHECK_LABEL_OK=1"
                    if /I "%%E"=="WIN11" set "RECHECK_LABEL_OK=1"
                )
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
        REM 3. Apply Windows 11 ARM64 Image via DISM + Dynamic SpBcd Specialize.xml Patch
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

        REM Dynamic Specialize.xml SpBcd removal on pure-WinPE CMD path
        call :patch_specialize_spbcd

        REM ----------------------------------------------------------------------------
        REM 4. Inject Signed Apple Silicon WDK Drivers + Optional WDDM + Borealis UMDs + Vulkan ICD
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 4/9: Injecting Apple Silicon ARM64 drivers via DISM...
        mkdir "W:\\AsiWin" >nul 2>&1
        set "DRIVERS_DIR=%STAGE_ROOT%\\Drivers"
        if not exist "%DRIVERS_DIR%" if exist "%STAGE_DRV%\\Drivers" set "DRIVERS_DIR=%STAGE_DRV%\\Drivers"
        if exist "%DRIVERS_DIR%" (
            REM Strip stray duplicate AppleBt.inf inside AppleWlanBt\\ when standalone AppleBt\\AppleBt.inf exists
            if exist "%DRIVERS_DIR%\\AppleBt\\AppleBt.inf" if exist "%DRIVERS_DIR%\\AppleWlanBt\\AppleBt.inf" (
                echo [AsiWin-Phase2] Removing stray duplicate AppleWlanBt\\AppleBt.inf before DISM /Recurse...
                del /F /Q "%DRIVERS_DIR%\\AppleWlanBt\\AppleBt.inf" >nul 2>&1
                if exist "%DRIVERS_DIR%\\AppleWlanBt\\applebt.cat" del /F /Q "%DRIVERS_DIR%\\AppleWlanBt\\applebt.cat" >nul 2>&1
            )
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

        REM Offline SYSTEM hive hardening: HiberbootEnabled=0, BitLocker policy, AllowUpgradesWithUnsupportedTPMOrCPU, DeviceGuard
        if exist "W:\\Windows\\System32\\config\\SYSTEM" (
            echo [AsiWin-Phase2] Applying offline SYSTEM hive hardening...
            reg.exe load HKLM\\ASIWIN_OFFLINE_SYS "W:\\Windows\\System32\\config\\SYSTEM" >nul 2>&1
            if not errorlevel 1 (
                reg.exe add "HKLM\\ASIWIN_OFFLINE_SYS\\ControlSet001\\Control\\Session Manager\\Power" /v HiberbootEnabled /t REG_DWORD /d 0 /f >nul 2>&1
                reg.exe add "HKLM\\ASIWIN_OFFLINE_SYS\\Setup\\MoSetup" /v AllowUpgradesWithUnsupportedTPMOrCPU /t REG_DWORD /d 1 /f >nul 2>&1
                if "%PREVENT_BITLOCKER%"=="1" (
                    reg.exe add "HKLM\\ASIWIN_OFFLINE_SYS\\ControlSet001\\Control\\BitLocker" /v PreventDeviceEncryption /t REG_DWORD /d 1 /f >nul 2>&1
                )
                if "%WHQL_SIGNED%"=="0" (
                    reg.exe add "HKLM\\ASIWIN_OFFLINE_SYS\\ControlSet001\\Control\\DeviceGuard" /v EnableVirtualizationBasedSecurity /t REG_DWORD /d 0 /f >nul 2>&1
                    reg.exe add "HKLM\\ASIWIN_OFFLINE_SYS\\ControlSet001\\Control\\DeviceGuard\\Scenarios\\HypervisorEnforcedCodeIntegrity" /v Enabled /t REG_DWORD /d 0 /f >nul 2>&1
                )
                reg.exe unload HKLM\\ASIWIN_OFFLINE_SYS >nul 2>&1
            )
        )

        REM ----------------------------------------------------------------------------
        REM 5. Copy Local Host-Extracted vendorfw + M4 ISP Aliases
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
                set "ISP_DST=W:\\Windows\\System32\\drivers\\AppleFirmware\\isp"
                if exist "!ISP_DST!" (
                    if not exist "!ISP_DST!\\isp-setfile-j413.bin" if exist "!ISP_DST!\\isp-setfile-j415.bin" copy /Y "!ISP_DST!\\isp-setfile-j415.bin" "!ISP_DST!\\isp-setfile-j413.bin" >nul 2>&1
                    if not exist "!ISP_DST!\\isp-setfile-j415.bin" if exist "!ISP_DST!\\isp-setfile-j413.bin" copy /Y "!ISP_DST!\\isp-setfile-j413.bin" "!ISP_DST!\\isp-setfile-j415.bin" >nul 2>&1
                    if not exist "!ISP_DST!\\isp-setfile-j713.bin" if exist "!ISP_DST!\\isp-setfile-j613.bin" copy /Y "!ISP_DST!\\isp-setfile-j613.bin" "!ISP_DST!\\isp-setfile-j713.bin" >nul 2>&1
                    if not exist "!ISP_DST!\\isp-setfile-j613.bin" if exist "!ISP_DST!\\isp-setfile-j713.bin" copy /Y "!ISP_DST!\\isp-setfile-j713.bin" "!ISP_DST!\\isp-setfile-j613.bin" >nul 2>&1
                    if not exist "!ISP_DST!\\isp-setfile-j715.bin" if exist "!ISP_DST!\\isp-setfile-j615.bin" copy /Y "!ISP_DST!\\isp-setfile-j615.bin" "!ISP_DST!\\isp-setfile-j715.bin" >nul 2>&1
                    if not exist "!ISP_DST!\\isp-setfile-j615.bin" if exist "!ISP_DST!\\isp-setfile-j715.bin" copy /Y "!ISP_DST!\\isp-setfile-j715.bin" "!ISP_DST!\\isp-setfile-j615.bin" >nul 2>&1
                    if not exist "!ISP_DST!\\isp-setfile-j616.bin" if exist "!ISP_DST!\\isp-setfile-j614.bin" copy /Y "!ISP_DST!\\isp-setfile-j614.bin" "!ISP_DST!\\isp-setfile-j616.bin" >nul 2>&1
                    if not exist "!ISP_DST!\\isp-setfile-j614.bin" if exist "!ISP_DST!\\isp-setfile-j616.bin" copy /Y "!ISP_DST!\\isp-setfile-j616.bin" "!ISP_DST!\\isp-setfile-j614.bin" >nul 2>&1
                )
            )
            mkdir "W:\\AsiWin\\Firmware" >nul 2>&1
            xcopy.exe "%FW_DIR%\\*" "W:\\AsiWin\\Firmware\\" /E /I /Y /H >nul
        )

        REM ----------------------------------------------------------------------------
        REM 6. Stage Unattend.xml, SetupComplete.cmd, AsiWinHealthSvc.ps1, BootGuard & Tools
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 6/9: Staging Unattend.xml, SetupComplete.cmd, AsiWinHealthSvc.ps1 and helper tools...
        mkdir "W:\\Windows\\Panther" >nul 2>&1
        mkdir "W:\\Windows\\Setup\\Scripts" >nul 2>&1
        mkdir "W:\\AsiWin" >nul 2>&1

        if exist "%STAGE_ROOT%\\\(unattendXmlFileName)" (
            copy /Y "%STAGE_ROOT%\\\(unattendXmlFileName)" "W:\\Windows\\Panther\\Unattend.xml" >nul
        ) else if exist "%STAGE_DRV%\\\(unattendXmlFileName)" (
            copy /Y "%STAGE_DRV%\\\(unattendXmlFileName)" "W:\\Windows\\Panther\\Unattend.xml" >nul
        )

        if exist "%STAGE_ROOT%\\\(setupCompleteCmdFileName)" (
            copy /Y "%STAGE_ROOT%\\\(setupCompleteCmdFileName)" "W:\\Windows\\Setup\\Scripts\\SetupComplete.cmd" >nul
        ) else if exist "%STAGE_DRV%\\\(setupCompleteCmdFileName)" (
            copy /Y "%STAGE_DRV%\\\(setupCompleteCmdFileName)" "W:\\Windows\\Setup\\Scripts\\SetupComplete.cmd" >nul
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

        if exist "%STAGE_ROOT%\\\(healthServiceScriptFileName)" (
            copy /Y "%STAGE_ROOT%\\\(healthServiceScriptFileName)" "W:\\AsiWin\\\(healthServiceScriptFileName)" >nul 2>&1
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
        REM 7. Build 5-Entry Profile-Aware UEFI BCD on WINESP (incl. {asiwin-thin-el2} fallback!)
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 7/9: Creating 5-entry UEFI BCD on WINESP S:\\EFI\\Microsoft\\Boot\\BCD ...
        bcdboot.exe W:\\Windows /s S: /f UEFI
        if errorlevel 1 (
            echo [AsiWin-Phase2] FATAL: bcdboot.exe failed, rc=!ERRORLEVEL!
            goto :fail
        )

        set "BCD_STORE=S:\\EFI\\Microsoft\\Boot\\BCD"
        set "GOLDEN_DESC=Windows 11 ARM64 (AsiWin \(profileDescTag))"
        set "SAFE_DESC=Windows 11 ARM64 (AsiWin Safe Mode + EMS)"
        set "DIAG_DESC=Windows 11 ARM64 (AsiWin Diagnostics + EMS)"
        set "THIN_DESC=Windows 11 ARM64 (AsiWin Thin-EL2 Fallback)"

        bcdedit.exe /store "%BCD_STORE%" /set {default} description "!GOLDEN_DESC!"
        if errorlevel 1 goto :bcd_fail
        bcdedit.exe /store "%BCD_STORE%" /set {default} hypervisorlaunchtype \(hvLaunch)
        if errorlevel 1 goto :bcd_fail
        bcdedit.exe /store "%BCD_STORE%" /set {default} vsmlaunchtype \(vsmLaunch)
        if errorlevel 1 goto :bcd_fail
        bcdedit.exe /store "%BCD_STORE%" /set {default} testsigning \(testSigningMode)
        if errorlevel 1 goto :bcd_fail
        bcdedit.exe /store "%BCD_STORE%" /set {default} nointegritychecks \(testSigningMode)
        if errorlevel 1 goto :bcd_fail
        bcdedit.exe /store "%BCD_STORE%" /set {default} recoveryenabled no
        bcdedit.exe /store "%BCD_STORE%" /set {default} bootmenupolicy Standard
        bcdedit.exe /store "%BCD_STORE%" /set {default} bootlog no
        bcdedit.exe /store "%BCD_STORE%" /set {default} sos no
        bcdedit.exe /store "%BCD_STORE%" /set {bootmgr} displaybootmenu no
        bcdedit.exe /store "%BCD_STORE%" /set {bootmgr} timeout 0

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
            bcdedit.exe /store "%BCD_STORE%" /set !SAFE_GUID! hypervisorlaunchtype off
            bcdedit.exe /store "%BCD_STORE%" /set !SAFE_GUID! vsmlaunchtype off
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

        REM Entry 5: Guaranteed Thin-EL2 Fallback {asiwin-thin-el2} [hypervisorlaunchtype=off, vsmlaunchtype=off]
        set "THIN_GUID="
        for /f "tokens=2 delims={}" %%G in ('bcdedit.exe /store "%BCD_STORE%" /copy {default} /d "!THIN_DESC!"') do (
            if not "%%G"=="" set "THIN_GUID={%%G}"
        )
        if defined THIN_GUID (
            bcdedit.exe /store "%BCD_STORE%" /set !THIN_GUID! hypervisorlaunchtype off
            bcdedit.exe /store "%BCD_STORE%" /set !THIN_GUID! vsmlaunchtype off
            bcdedit.exe /store "%BCD_STORE%" /displayorder !THIN_GUID! /addlast
        )

        REM ----------------------------------------------------------------------------
        REM 8. Locale-Independent 4Kn NTFS Volume Cleanliness Verification
        REM    [Pure exit codes from chkdsk /f /x + read-only chkdsk + fsutil - ZERO English text matching!]
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 8/9: Running chkdsk.exe W: /f /x and verifying volume cleanliness...
        chkdsk.exe W: /f /x
        if errorlevel 1 (
            echo [AsiWin-Phase2] FATAL: chkdsk.exe W: /f /x reported filesystem errors, rc=!ERRORLEVEL!
            goto :fail
        )
        chkdsk.exe W: > "X:\\asiwin_chkdsk_verify.txt" 2>&1
        if errorlevel 1 (
            type "X:\\asiwin_chkdsk_verify.txt"
            echo [AsiWin-Phase2] FATAL: Read-only chkdsk.exe W: reported unclean NTFS volume, rc=!ERRORLEVEL!
            goto :fail
        )
        fsutil.exe dirty query W: > "X:\\asiwin_dirty.txt" 2>&1
        type "X:\\asiwin_dirty.txt"
        if errorlevel 1 (
            echo [AsiWin-Phase2] FATAL: fsutil.exe dirty query W: failed, rc=!ERRORLEVEL!
            goto :fail
        )

        REM ----------------------------------------------------------------------------
        REM 9. Write Phase-2 Diagnostic Marker & Reboot Cleanly into Windows 11 ARM64
        REM ----------------------------------------------------------------------------
        echo [AsiWin-Phase2] Step 9/9: Writing \(phase2CompletionMarkerFileName) and rebooting...
        set "MARKER_STAGE=%STAGE_DRV%\\\(phase2CompletionMarkerFileName)"
        mkdir "S:\\EFI\\ASIWIN" >nul 2>&1
        set "MARKER_ESP=S:\\EFI\\ASIWIN\\phase2_complete.flag"
        (
            echo {
            echo   "schemaVersion": 3,
            echo   "bootProfile": "%BOOT_PROFILE%",
            echo   "win11PartitionGuid": "%EXPECTED_WIN11_GUID%",
            echo   "winEspPartitionGuid": "%EXPECTED_WINESP_GUID%",
            echo   "asiWinTmpPartitionGuid": "%EXPECTED_TMP_GUID%",
            echo   "el2VaultPartitionGuid": "%EXPECTED_VAULT_GUID%",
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
        REM Helper Subroutines [Pure CMD built-ins + diskpart/find/takeown/icacls only]
        REM ============================================================================

        :is_uint
        set "%~2=0"
        set "_IU_V=%~1"
        if not defined _IU_V exit /b 0
        set "_IU_R=%_IU_V%"
        for %%D in (0 1 2 3 4 5 6 7 8 9) do set "_IU_R=!_IU_R:%%D=!"
        if not defined _IU_R set "%~2=1"
        exit /b 0

        :is_guid
        set "%~2=0"
        set "_IG_V=%~1"
        if not defined _IG_V exit /b 0
        if "%_IG_V:~35,1%"=="" exit /b 0
        if not "%_IG_V:~36,1%"=="" exit /b 0
        if not "%_IG_V:~8,1%"=="-" exit /b 0
        if not "%_IG_V:~13,1%"=="-" exit /b 0
        if not "%_IG_V:~18,1%"=="-" exit /b 0
        if not "%_IG_V:~23,1%"=="-" exit /b 0
        set "_IG_R=%_IG_V%"
        for %%H in (0 1 2 3 4 5 6 7 8 9 A B C D E F -) do set "_IG_R=!_IG_R:%%H=!"
        if not defined _IG_R set "%~2=1"
        exit /b 0

        :extract_first_guid
        set "%~2="
        for /f "usebackq tokens=1,2 delims=:" %%A in ("%~1") do (
            if not defined %~2 (
                for /f "tokens=1" %%V in ("%%B") do (
                    call :is_guid "%%V" _EFG_OK
                    if "!_EFG_OK!"=="1" set "%~2=%%V"
                )
            )
        )
        exit /b 0

        :patch_specialize_spbcd
        set "SPEC_XML=W:\\Windows\\System32\\Sysprep\\ActionFiles\\Specialize.xml"
        if not exist "%SPEC_XML%" exit /b 0
        if exist "%STAGE_ROOT%\\Specialize.xml" (
            echo [AsiWin-Phase2] Installing pre-patched SpBcd-free Specialize.xml...
            if not exist "%SPEC_XML%.asiwin-orig" copy /Y "%SPEC_XML%" "%SPEC_XML%.asiwin-orig" >nul 2>&1
            takeown.exe /F "%SPEC_XML%" >nul 2>&1
            icacls.exe "%SPEC_XML%" /grant *S-1-5-32-544:F >nul 2>&1
            attrib.exe -R "%SPEC_XML%" >nul 2>&1
            copy /Y "%STAGE_ROOT%\\Specialize.xml" "%SPEC_XML%" >nul 2>&1
            exit /b 0
        )
        find.exe /I "spbcd.dll" < "%SPEC_XML%" >nul 2>&1
        if errorlevel 1 (
            echo [AsiWin-Phase2] Specialize.xml already has no spbcd.dll entry.
            exit /b 0
        )
        echo [AsiWin-Phase2] Dynamically stripping spbcd.dll from Specialize.xml [pure-WinPE find.exe]...
        if not exist "%SPEC_XML%.asiwin-orig" copy /Y "%SPEC_XML%" "%SPEC_XML%.asiwin-orig" >nul 2>&1
        takeown.exe /F "%SPEC_XML%" >nul 2>&1
        icacls.exe "%SPEC_XML%" /grant *S-1-5-32-544:F >nul 2>&1
        attrib.exe -R "%SPEC_XML%" >nul 2>&1
        find.exe /V /I "spbcd.dll" < "%SPEC_XML%" > "X:\\asiwin_specialize_patched.xml"
        find.exe /I "</sysprepInformation>" < "X:\\asiwin_specialize_patched.xml" >nul 2>&1
        if errorlevel 1 (
            echo [AsiWin-Phase2] WARN: Patched Specialize.xml validation failed; preserving original.
            exit /b 0
        )
        copy /Y "X:\\asiwin_specialize_patched.xml" "%SPEC_XML%" >nul 2>&1
        exit /b 0

        :scan_disk
        set "CUR_DISK=%~1"
        (
            echo select disk %CUR_DISK%
            echo list partition
            echo exit
        ) > "X:\\asiwin_dp_parts.txt"
        diskpart.exe /s "X:\\asiwin_dp_parts.txt" > "X:\\asiwin_dp_parts_out.txt"
        if errorlevel 1 exit /b 0
        for /f "usebackq tokens=1,2,3" %%A in ("X:\\asiwin_dp_parts_out.txt") do (
            if not "%%C"=="" (
                call :is_uint "%%B" IS_PART_NUM
                if "!IS_PART_NUM!"=="1" (
                    set "_PFIRST=%%A"
                    if not "!_PFIRST:~0,1!"=="-" (
                        call :inspect_partition %CUR_DISK% %%B
                    )
                )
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
        call :extract_first_guid "X:\\asiwin_dp_detail_out.txt" PART_TYPE
        if not defined PART_TYPE exit /b 0

        REM HARD SAFETY GUARD: NEVER touch Apple APFS, iSCPreboot, Recovery, Apple_Boot, HFS+, CoreStorage, or ASIWIN_EL2_VAULT!
        if /I "%PART_TYPE%"=="7C3457EF-0000-11AA-AA11-00306543ECAC" exit /b 0
        if /I "%PART_TYPE%"=="69646961-6700-11AA-AA11-00306543ECAC" exit /b 0
        if /I "%PART_TYPE%"=="52637672-7900-11AA-AA11-00306543ECAC" exit /b 0
        if /I "%PART_TYPE%"=="426F6F74-0000-11AA-AA11-00306543ECAC" exit /b 0
        if /I "%PART_TYPE%"=="48465300-0000-11AA-AA11-00306543ECAC" exit /b 0
        if /I "%PART_TYPE%"=="53746F72-6167-11AA-AA11-00306543ECAC" exit /b 0
        if /I "%PART_TYPE%"=="\(PartitionPlan.el2VaultGptTypeGuid)" exit /b 0

        set "VOL_FOUND=0"
        set "VOL_TOK4="
        set "VOL_TOK5="
        set "VOL_TOK6="
        for /f "usebackq tokens=1,2,3,4,5,6" %%A in ("X:\\asiwin_dp_detail_out.txt") do (
            if "%%A"=="*" (
                call :is_uint "%%C" IP_VOL_NUM
                if "!IP_VOL_NUM!"=="1" (
                    set "VOL_FOUND=1"
                    set "VOL_TOK4=%%D"
                    set "VOL_TOK5=%%E"
                    set "VOL_TOK6=%%F"
                )
            )
        )
        if not "%VOL_FOUND%"=="1" exit /b 0

        REM Hard-reject any protected macOS, recovery, stub, vault, or staging volume label
        if /I "%VOL_TOK4%"=="ASIWIN_TMP" exit /b 0
        if /I "%VOL_TOK5%"=="ASIWIN_TMP" exit /b 0
        if /I "%VOL_TOK4%"=="ASIWIN_EL2_VAULT" exit /b 0
        if /I "%VOL_TOK5%"=="ASIWIN_EL2_VAULT" exit /b 0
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
