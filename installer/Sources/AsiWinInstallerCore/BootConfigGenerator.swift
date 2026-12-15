// SPDX-License-Identifier: MIT
// Copyright (c) 2026 AsiWin Project Contributors

import CryptoKit
import Foundation

// MARK: - Boot Configuration Spec (WINESP:\EFI\ASIWIN\boot.cfg)

public struct BootConfigSpec: Codable, Equatable, Sendable {
    public let schemaVersion: Int
    public let profile: BootSecurityProfile
    public let el2WX: Bool
    public let featNV2: Bool
    public let winFlagsHex: String
    public let vaultGuid: String
    public let activeSlot: String
    public let maxAttempts: Int
    public let socId: String
    public let boardId: String
    public let bootBinName: String
    public let whqlSigned: Bool
    public let silentBoot: Bool

    public init(
        schemaVersion: Int = 1,
        profile: BootSecurityProfile = .gamingPerformance,
        el2WX: Bool? = nil,
        featNV2: Bool? = nil,
        winFlagsHex: String? = nil,
        vaultGuid: String = Phase2DeployGenerator.placeholderVaultGuid,
        activeSlot: String = "A",
        maxAttempts: Int = 3,
        socId: String = "t8132",
        boardId: String = "j715",
        bootBinName: String? = nil,
        whqlSigned: Bool = false,
        silentBoot: Bool = true
    ) {
        self.schemaVersion = schemaVersion
        self.profile = profile
        self.el2WX = el2WX ?? profile.el2WXEnabled
        self.featNV2 = featNV2 ?? profile.featNV2Enabled
        self.winFlagsHex = winFlagsHex ?? profile.canonicalM4WinFlagsHex
        self.vaultGuid = Phase2DeployGenerator.normalizeGuid(vaultGuid)
        self.activeSlot = activeSlot.uppercased() == "B" ? "B" : "A"
        self.maxAttempts = max(1, maxAttempts)
        self.socId = socId.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        self.boardId = boardId.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        self.bootBinName = bootBinName ?? StubOSManager.bootBinName(forSocId: socId)
        self.whqlSigned = whqlSigned
        self.silentBoot = silentBoot
    }
}

// MARK: - A/B Boot Slots Manifest (WINESP:\EFI\ASIWIN\boot_slots.json)

public struct BootSlotEntry: Codable, Equatable, Sendable {
    public let bootBin: String
    public let sha256: String
    public let profile: String
    public let state: String
    public let confirmedGood: Bool

    public init(
        bootBin: String,
        sha256: String,
        profile: String,
        state: String,
        confirmedGood: Bool
    ) {
        self.bootBin = bootBin
        self.sha256 = sha256.lowercased()
        self.profile = profile
        self.state = state
        self.confirmedGood = confirmedGood
    }

    private enum CodingKeys: String, CodingKey {
        case bootBin = "boot_bin"
        case sha256
        case profile
        case state
        case confirmedGood = "confirmed_good"
    }
}

public struct BootSlotsManifest: Codable, Equatable, Sendable {
    public let schemaVersion: Int
    public let activeSlot: String
    public let slotAState: String
    public let slotBState: String
    public let bootAttempts: Int
    public let maxAttempts: Int
    public let slotA: BootSlotEntry
    public let slotB: BootSlotEntry
    public let updatedAt: Date

    public init(
        schemaVersion: Int = 1,
        activeSlot: String = "A",
        slotAState: String = "trial",
        slotBState: String = "confirmed",
        bootAttempts: Int = 0,
        maxAttempts: Int = 3,
        slotA: BootSlotEntry,
        slotB: BootSlotEntry,
        updatedAt: Date = Date()
    ) {
        self.schemaVersion = schemaVersion
        self.activeSlot = activeSlot
        self.slotAState = slotAState
        self.slotBState = slotBState
        self.bootAttempts = bootAttempts
        self.maxAttempts = maxAttempts
        self.slotA = slotA
        self.slotB = slotB
        self.updatedAt = updatedAt
    }

    private enum CodingKeys: String, CodingKey {
        case schemaVersion = "schema_version"
        case activeSlot = "active_slot"
        case slotAState = "slot_a_state"
        case slotBState = "slot_b_state"
        case bootAttempts = "boot_attempts"
        case maxAttempts = "max_attempts"
        case slotA = "slot_a"
        case slotB = "slot_b"
        case updatedAt = "updated_at"
    }
}

// MARK: - BootConfigGenerator (boot.cfg, boot_slots.json, 4096-byte ASIVAULT header)

public enum BootConfigGenerator {
    public static let bootCfgFileName = "boot.cfg"
    public static let bootSlotsFileName = "boot_slots.json"
    public static let vaultInitImageFileName = "asiwin_vault_init.bin"

    public static let vaultHeaderSize = 4096
    public static let vaultMagic = Data("ASIVAULT".utf8)
    public static let vaultVersion: UInt32 = 1
    public static let vaultCrc32Offset = 0xFC
    public static let defaultMaxBootAttempts = 3

    // MARK: - Build & Render boot.cfg

    public static func makeBootConfigSpec(
        hardware: HardwareSnapshot?,
        options: InstallOptions,
        vaultGuid: String = Phase2DeployGenerator.placeholderVaultGuid
    ) -> BootConfigSpec {
        let socId = hardware?.socProfile.socId ?? "t8132"
        let boardId = hardware?.boardProfile?.boardId ?? HardwareInspector.resolveBoardProfile(
            modelIdentifier: hardware?.modelIdentifier ?? "Mac16,13"
        ).boardId
        let bootBinName = hardware?.socProfile.bootBinName ?? StubOSManager.bootBinName(forSocId: socId)
        return BootConfigSpec(
            schemaVersion: 1,
            profile: options.bootProfile,
            el2WX: options.bootProfile.el2WXEnabled,
            featNV2: options.bootProfile.featNV2Enabled,
            winFlagsHex: options.resolvedWinFlagsHex,
            vaultGuid: vaultGuid,
            activeSlot: "A",
            maxAttempts: defaultMaxBootAttempts,
            socId: socId,
            boardId: boardId,
            bootBinName: bootBinName,
            whqlSigned: options.whqlSigned,
            silentBoot: true
        )
    }

    public static func renderBootCfg(_ spec: BootConfigSpec) -> String {
        let lines: [String] = [
            "# AsiWin EL2 Boot Configuration (WINESP:\\EFI\\ASIWIN\\boot.cfg)",
            "schema=\(spec.schemaVersion)",
            "profile=\(spec.profile.rawValue)",
            "el2_wx=\(spec.el2WX ? 1 : 0)",
            "feat_nv2=\(spec.featNV2 ? 1 : 0)",
            "win_flags=\(spec.winFlagsHex)",
            "vault_guid=\(Phase2DeployGenerator.normalizeGuid(spec.vaultGuid))",
            "active_slot=\(spec.activeSlot)",
            "max_attempts=\(spec.maxAttempts)",
            "soc_id=\(spec.socId)",
            "board_id=\(spec.boardId)",
            "boot_bin=\(spec.bootBinName)",
            "whql_signed=\(spec.whqlSigned ? 1 : 0)",
            "silent_boot=\(spec.silentBoot ? 1 : 0)"
        ]
        return lines.joined(separator: "\n") + "\n"
    }

    public static func parseBootCfg(_ text: String) -> [String: String] {
        var result: [String: String] = [:]
        for rawLine in text.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            if line.isEmpty || line.hasPrefix("#") { continue }
            guard let eq = line.firstIndex(of: "=") else { continue }
            let key = String(line[..<eq]).trimmingCharacters(in: .whitespaces)
            let value = String(line[line.index(after: eq)...]).trimmingCharacters(in: .whitespaces)
            if !key.isEmpty {
                result[key] = value
            }
        }
        return result
    }

    // MARK: - Build & Render boot_slots.json

    public static func makeBootSlotsManifest(
        profile: BootSecurityProfile,
        slotASha256: String,
        slotBSha256: String? = nil,
        maxAttempts: Int = defaultMaxBootAttempts,
        updatedAt: Date = Date()
    ) -> BootSlotsManifest {
        let cleanA = slotASha256.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let cleanB = (slotBSha256 ?? cleanA).trimmingCharacters(in: .whitespacesAndNewlines).lowercased()

        let slotA = BootSlotEntry(
            bootBin: "EFI/ASIWIN/slot_a/boot.bin",
            sha256: cleanA,
            profile: profile.rawValue,
            state: "trial",
            confirmedGood: false
        )
        let slotB = BootSlotEntry(
            bootBin: "EFI/ASIWIN/slot_b/boot.bin",
            sha256: cleanB,
            profile: profile.rawValue,
            state: "confirmed",
            confirmedGood: true
        )

        return BootSlotsManifest(
            schemaVersion: 1,
            activeSlot: "A",
            slotAState: "trial",
            slotBState: "confirmed",
            bootAttempts: 0,
            maxAttempts: max(1, maxAttempts),
            slotA: slotA,
            slotB: slotB,
            updatedAt: updatedAt
        )
    }

    public static func makeBootSlotsManifest(
        profile: BootSecurityProfile,
        bootBinSourceURL: URL?,
        maxAttempts: Int = defaultMaxBootAttempts
    ) -> BootSlotsManifest {
        let digest: String
        if let url = bootBinSourceURL,
           FileManager.default.fileExists(atPath: url.path),
           let data = try? Data(contentsOf: url, options: .mappedIfSafe) {
            digest = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
        } else {
            digest = String(repeating: "0", count: 64)
        }
        return makeBootSlotsManifest(
            profile: profile,
            slotASha256: digest,
            slotBSha256: digest,
            maxAttempts: maxAttempts
        )
    }

    public static func renderBootSlotsJSON(_ manifest: BootSlotsManifest) throws -> String {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        encoder.dateEncodingStrategy = .iso8601
        let data = try encoder.encode(manifest)
        guard let text = String(data: data, encoding: .utf8) else {
            throw NSError(domain: "AsiWinBootConfig", code: 1, userInfo: [NSLocalizedDescriptionKey: "UTF-8 encode failed"])
        }
        return text + "\n"
    }

    public static func decodeBootSlotsJSON(_ data: Data) throws -> BootSlotsManifest {
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        return try decoder.decode(BootSlotsManifest.self, from: data)
    }

    // MARK: - 4096-Byte Initial ASIWIN_EL2_VAULT Header (ASIVAULT v1 + IEEE CRC32)

    /// Computes standard IEEE 802.3 CRC32 (reflected polynomial `0xEDB88320`).
    public static func ieeeCRC32(_ data: Data) -> UInt32 {
        var crc: UInt32 = 0xFFFF_FFFF
        for byte in data {
            crc ^= UInt32(byte)
            for _ in 0..<8 {
                let mask = UInt32(bitPattern: -Int32(crc & 1))
                crc = (crc >> 1) ^ (0xEDB8_8320 & mask)
            }
        }
        return ~crc
    }

    /// Renders a canonical 4096-byte initial `ASIWIN_EL2_VAULT` header:
    /// - `[0x00..0x07]`: `"ASIVAULT"` magic
    /// - `[0x08..0x0B]`: version (`1` LE)
    /// - `[0x0C..0x0F]`: header size (`4096` LE)
    /// - `[0x10..0x17]`: ping-pong `epoch_a` (`0` LE)
    /// - `[0x18..0x1F]`: ping-pong `epoch_b` (`0` LE)
    /// - `[0x20..0x23]`: `active_slot` (`0` LE)
    /// - `[0x24..0x27]`: `flags` (`0` LE, fresh unsealed)
    /// - `[0x28..0x37]`: 16-byte vault partition UUID (or zero if bound later)
    /// - `[0x38..0x47]`: 16-byte ASCII NUL-padded `soc_id`
    /// - `[0x48..0x57]`: 16-byte ASCII NUL-padded `board_id`
    /// - `[0xFC..0xFF]`: IEEE 802.3 CRC32 over the 4096-byte page (with `[0xFC..0xFF]` zeroed)
    public static func renderInitialVaultHeader(
        socId: String = "",
        boardId: String = "",
        vaultGuid: String? = nil
    ) -> Data {
        var buf = Data(repeating: 0, count: vaultHeaderSize)

        func writeLE32(_ value: UInt32, at offset: Int) {
            buf[offset]     = UInt8(value & 0xFF)
            buf[offset + 1] = UInt8((value >> 8) & 0xFF)
            buf[offset + 2] = UInt8((value >> 16) & 0xFF)
            buf[offset + 3] = UInt8((value >> 24) & 0xFF)
        }

        func writeASCII(_ text: String, at offset: Int, maxLen: Int) {
            let bytes = Array(text.utf8.prefix(maxLen - 1))
            for (i, b) in bytes.enumerated() {
                buf[offset + i] = b
            }
        }

        // Magic "ASIVAULT"
        buf.replaceSubrange(0..<8, with: vaultMagic)
        // Version = 1
        writeLE32(vaultVersion, at: 0x08)
        // Header size = 4096
        writeLE32(UInt32(vaultHeaderSize), at: 0x0C)
        // epochA [0x10..0x17], epochB [0x18..0x1F], activeSlot [0x20..0x23], flags [0x24..0x27] remain 0

        if let rawGuid = vaultGuid,
           let parsed = UUID(uuidString: Phase2DeployGenerator.normalizeGuid(rawGuid)) {
            var uuidBytes = parsed.uuid
            withUnsafeBytes(of: &uuidBytes) { rawPtr in
                for i in 0..<min(16, rawPtr.count) {
                    buf[0x28 + i] = rawPtr[i]
                }
            }
        }

        writeASCII(socId.lowercased(), at: 0x38, maxLen: 16)
        writeASCII(boardId.lowercased(), at: 0x48, maxLen: 16)

        // Compute IEEE CRC32 across the entire 4096-byte header with CRC field zeroed
        let crc = ieeeCRC32(buf)
        writeLE32(crc, at: vaultCrc32Offset)
        return buf
    }

    public static func verifyVaultHeader(_ data: Data) -> Bool {
        guard data.count == vaultHeaderSize else { return false }
        guard data.prefix(8) == vaultMagic else { return false }

        func readLE32(at offset: Int) -> UInt32 {
            UInt32(data[offset]) |
                (UInt32(data[offset + 1]) << 8) |
                (UInt32(data[offset + 2]) << 16) |
                (UInt32(data[offset + 3]) << 24)
        }

        let version = readLE32(at: 0x08)
        let hdrSize = readLE32(at: 0x0C)
        guard version == vaultVersion, hdrSize == UInt32(vaultHeaderSize) else {
            return false
        }

        let storedCrc = readLE32(at: vaultCrc32Offset)
        var zeroed = data
        zeroed[vaultCrc32Offset] = 0
        zeroed[vaultCrc32Offset + 1] = 0
        zeroed[vaultCrc32Offset + 2] = 0
        zeroed[vaultCrc32Offset + 3] = 0
        return ieeeCRC32(zeroed) == storedCrc
    }
}
