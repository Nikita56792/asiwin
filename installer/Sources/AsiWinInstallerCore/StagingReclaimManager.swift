import Foundation

public struct ReclaimSafetyVerification: Equatable, Sendable {
    public let isSafeToReclaim: Bool
    public let reason: String
    public let verifiedGuid: String?

    public init(isSafeToReclaim: Bool, reason: String, verifiedGuid: String? = nil) {
        self.isSafeToReclaim = isSafeToReclaim
        self.reason = reason
        self.verifiedGuid = verifiedGuid
    }
}

public struct InstalledStagingArtifacts: Equatable, Sendable {
    public let reclaimScriptURL: URL
    public let privilegedReclaimScriptMetaURL: URL
    public let launchAgentPlistURL: URL
    public let launchDaemonPlistMetaURL: URL
    public let stateJSONURL: URL
    public let cleanupPendingURL: URL
    public let firstBootScriptURL: URL
    public let deployManifestURL: URL
    public let phase2DeployScriptURL: URL
    public let phase2DeployCmdScriptURL: URL
    public let unattendXmlURL: URL
    public let startnetCmdURL: URL
    public let setupCompleteCmdURL: URL
    public let healthServiceScriptURL: URL
    public let specializePatcherScriptURL: URL
    public let bootCfgURL: URL
    public let bootSlotsURL: URL
    public let vaultInitImageURL: URL
    public let recoveryInstallConfigURL: URL
    public let stubMetaDirectoryURL: URL

    public init(
        reclaimScriptURL: URL,
        privilegedReclaimScriptMetaURL: URL? = nil,
        launchAgentPlistURL: URL,
        launchDaemonPlistMetaURL: URL? = nil,
        stateJSONURL: URL,
        cleanupPendingURL: URL,
        firstBootScriptURL: URL,
        deployManifestURL: URL,
        phase2DeployScriptURL: URL,
        phase2DeployCmdScriptURL: URL? = nil,
        unattendXmlURL: URL,
        startnetCmdURL: URL,
        setupCompleteCmdURL: URL? = nil,
        healthServiceScriptURL: URL? = nil,
        specializePatcherScriptURL: URL? = nil,
        bootCfgURL: URL? = nil,
        bootSlotsURL: URL? = nil,
        vaultInitImageURL: URL? = nil,
        recoveryInstallConfigURL: URL? = nil,
        stubMetaDirectoryURL: URL
    ) {
        let metaRoot = deployManifestURL.deletingLastPathComponent()
        self.reclaimScriptURL = reclaimScriptURL
        self.privilegedReclaimScriptMetaURL = privilegedReclaimScriptMetaURL
            ?? metaRoot.appendingPathComponent(StagingReclaimManager.reclaimScriptFileName)
        self.launchAgentPlistURL = launchAgentPlistURL
        self.launchDaemonPlistMetaURL = launchDaemonPlistMetaURL
            ?? metaRoot.appendingPathComponent(StagingReclaimManager.launchDaemonPlistFileName)
        self.stateJSONURL = stateJSONURL
        self.cleanupPendingURL = cleanupPendingURL
        self.firstBootScriptURL = firstBootScriptURL
        self.deployManifestURL = deployManifestURL
        self.phase2DeployScriptURL = phase2DeployScriptURL
        self.phase2DeployCmdScriptURL = phase2DeployCmdScriptURL ?? phase2DeployScriptURL
            .deletingLastPathComponent()
            .appendingPathComponent(Phase2DeployGenerator.phase2CmdScriptFileName)
        self.unattendXmlURL = unattendXmlURL
        self.startnetCmdURL = startnetCmdURL
        self.setupCompleteCmdURL = setupCompleteCmdURL
            ?? metaRoot.appendingPathComponent(Phase2DeployGenerator.setupCompleteCmdFileName)
        self.healthServiceScriptURL = healthServiceScriptURL
            ?? metaRoot.appendingPathComponent(Phase2DeployGenerator.healthServiceScriptFileName)
        self.specializePatcherScriptURL = specializePatcherScriptURL
            ?? metaRoot.appendingPathComponent(SpecializeXmlPatcher.standalonePatcherScriptFileName)
        self.bootCfgURL = bootCfgURL
            ?? metaRoot.appendingPathComponent(BootConfigGenerator.bootCfgFileName)
        self.bootSlotsURL = bootSlotsURL
            ?? metaRoot.appendingPathComponent(BootConfigGenerator.bootSlotsFileName)
        self.vaultInitImageURL = vaultInitImageURL
            ?? metaRoot.appendingPathComponent(BootConfigGenerator.vaultInitImageFileName)
        self.recoveryInstallConfigURL = recoveryInstallConfigURL
            ?? metaRoot.appendingPathComponent("recovery/\(StubOSManager.recoveryInstallConfigFileName)")
        self.stubMetaDirectoryURL = stubMetaDirectoryURL
    }
}

public enum StagingReclaimManager {
    public static let launchAgentLabel = "com.asiwin.postinstall-reclaim"
    public static let launchDaemonLabel = "com.asiwin.postinstall-reclaim"
    public static let launchDaemonPlistFileName = "com.asiwin.postinstall-reclaim.daemon.plist"
    public static let launchDaemonPlistPath = "/Library/LaunchDaemons/com.asiwin.postinstall-reclaim.plist"
    public static let privilegedReclaimScriptPath = "/Library/Application Support/AsiWin/reclaim_staging_partition.sh"
    public static let privilegedReclaimLogPath = "/var/log/asiwin-postinstall-reclaim.log"
    public static let stagingVolumeName = PartitionPlan.stagingVolumeName // "ASIWIN_TMP"
    public static let installStateFileName = "ASIWIN_INSTALL_STATE.json"
    public static let cleanupPendingMarkerName = ".asiwin_cleanup_pending"
    public static let completionMarkerFileName = "ASIWIN_INSTALL_COMPLETE.json"
    public static let winEspCompletionFlagRelativePath = "EFI/ASIWIN/install_complete.flag"
    public static let firstBootScriptFileName = "asiwin_firstboot_complete.ps1"
    public static let reclaimScriptFileName = "reclaim_staging_partition.sh"

    private static let protectedVolumeNamesLower: Set<String> = [
        "macintosh hd", "win11", "winesp", "asiwin", "asiwin_el2_vault",
        "preboot", "recovery", "vm", "system", "data"
    ]

    // MARK: - Strict GPT Unique Partition GUID & Label Safety Gate

    /// Strictly verifies that a reclaim target is ONLY `ASIWIN_TMP` (matching its expected GPT Unique Partition GUID
    /// when recorded), NEVER overlaps `Macintosh HD`, `WINESP`, `WIN11`, `AsiWin`, `Recovery`, or `disk0s1..3`,
    /// and carries a verified Windows 11 installation completion marker when `requireCompletionMarker == true`.
    public static func verifySafeReclaimTarget(
        staging: StagingPartitionInfo,
        expectedStagingGuid: String? = nil,
        protectedGuids: Set<String> = [],
        requireCompletionMarker: Bool = true
    ) -> ReclaimSafetyVerification {
        let trimmedName = staging.volumeName.trimmingCharacters(in: .whitespacesAndNewlines)
        guard trimmedName == stagingVolumeName else {
            return ReclaimSafetyVerification(
                isSafeToReclaim: false,
                reason: "SAFETY REFUSAL: Volume label '\(trimmedName)' is not strictly \(stagingVolumeName)."
            )
        }
        guard !protectedVolumeNamesLower.contains(trimmedName.lowercased()) else {
            return ReclaimSafetyVerification(
                isSafeToReclaim: false,
                reason: "SAFETY REFUSAL: Refusing to touch protected volume '\(trimmedName)'."
            )
        }

        let dev = staging.deviceIdentifier.trimmingCharacters(in: .whitespacesAndNewlines)
        let store = staging.apfsPhysicalStore.trimmingCharacters(in: .whitespacesAndNewlines)
        guard dev.range(of: #"^disk\d+s\d+$"#, options: .regularExpression) != nil else {
            return ReclaimSafetyVerification(
                isSafeToReclaim: false,
                reason: "SAFETY REFUSAL: Invalid staging slice identifier '\(dev)'."
            )
        }
        guard store.range(of: #"^disk\d+s\d+$"#, options: .regularExpression) != nil else {
            return ReclaimSafetyVerification(
                isSafeToReclaim: false,
                reason: "SAFETY REFUSAL: Invalid APFS physical store identifier '\(store)'."
            )
        }
        if dev == store || dev == "disk0s1" || dev == "disk0s2" || dev == "disk0s3" {
            return ReclaimSafetyVerification(
                isSafeToReclaim: false,
                reason: "SAFETY REFUSAL: Refusing to erase protected internal Apple Silicon or APFS store slice '\(dev)'."
            )
        }

        var normalizedProtected = Set(protectedGuids.map { Phase2DeployGenerator.normalizeGuid($0) }.filter { !$0.isEmpty })
        normalizedProtected.insert(Phase2DeployGenerator.normalizeGuid(PartitionPlan.el2VaultGptTypeGuid))
        let actualGuid = staging.partitionGuid.map { Phase2DeployGenerator.normalizeGuid($0) }

        if let actual = actualGuid, !actual.isEmpty {
            guard Phase2DeployGenerator.isValidPartitionGuid(actual) else {
                return ReclaimSafetyVerification(
                    isSafeToReclaim: false,
                    reason: "SAFETY REFUSAL: Malformed staging GPT Unique Partition GUID '\(actual)'."
                )
            }
            if normalizedProtected.contains(actual) {
                return ReclaimSafetyVerification(
                    isSafeToReclaim: false,
                    reason: "SAFETY REFUSAL: Staging GUID \(actual) matches a protected partition (Macintosh HD/WINESP/ASIWIN_EL2_VAULT/WIN11/AsiWin/Recovery)."
                )
            }
        }

        if let expectedRaw = expectedStagingGuid?.trimmingCharacters(in: .whitespacesAndNewlines), !expectedRaw.isEmpty {
            let expected = Phase2DeployGenerator.normalizeGuid(expectedRaw)
            guard Phase2DeployGenerator.isValidPartitionGuid(expected) else {
                return ReclaimSafetyVerification(
                    isSafeToReclaim: false,
                    reason: "SAFETY REFUSAL: Expected staging GUID '\(expectedRaw)' is malformed."
                )
            }
            if normalizedProtected.contains(expected) {
                return ReclaimSafetyVerification(
                    isSafeToReclaim: false,
                    reason: "SAFETY REFUSAL: Expected staging GUID \(expected) collides with a protected partition."
                )
            }
            guard let actual = actualGuid, actual == expected else {
                return ReclaimSafetyVerification(
                    isSafeToReclaim: false,
                    reason: "SAFETY REFUSAL: Live GPT Unique Partition GUID '\(actualGuid ?? "nil")' does not match expected ASIWIN_TMP GUID '\(expected)'."
                )
            }
        }

        if requireCompletionMarker && !staging.completionMarkerPresent {
            return ReclaimSafetyVerification(
                isSafeToReclaim: false,
                reason: "WIN11 installation completion marker not yet present — deferring ASIWIN_TMP reclaim.",
                verifiedGuid: actualGuid
            )
        }

        return ReclaimSafetyVerification(
            isSafeToReclaim: true,
            reason: "Verified safe ASIWIN_TMP reclaim target (\(dev), GUID=\(actualGuid ?? "label-verified")).",
            verifiedGuid: actualGuid
        )
    }

    // MARK: - Canonical Paths (Configurable Home for Testability)

    public static func supportDirectoryURL(
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser
    ) -> URL {
        homeDirectory
            .appendingPathComponent("Library", isDirectory: true)
            .appendingPathComponent("Application Support", isDirectory: true)
            .appendingPathComponent("AsiWin", isDirectory: true)
    }

    public static func reclaimScriptURL(
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser
    ) -> URL {
        supportDirectoryURL(homeDirectory: homeDirectory)
            .appendingPathComponent(reclaimScriptFileName, isDirectory: false)
    }

    public static func launchAgentsDirectoryURL(
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser
    ) -> URL {
        homeDirectory
            .appendingPathComponent("Library", isDirectory: true)
            .appendingPathComponent("LaunchAgents", isDirectory: true)
    }

    public static func launchAgentPlistURL(
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser
    ) -> URL {
        launchAgentsDirectoryURL(homeDirectory: homeDirectory)
            .appendingPathComponent("\(launchAgentLabel).plist", isDirectory: false)
    }

    public static func reclaimLogURL(
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser
    ) -> URL {
        homeDirectory
            .appendingPathComponent("Library", isDirectory: true)
            .appendingPathComponent("Logs", isDirectory: true)
            .appendingPathComponent("AsiWinInstaller", isDirectory: true)
            .appendingPathComponent("postinstall-reclaim.log", isDirectory: false)
    }

    // MARK: - Structured Install State (ASIWIN_INSTALL_STATE.json)

    public static func makeInstallState(
        hardware: HardwareSnapshot?,
        plan: PartitionPlan,
        options: InstallOptions,
        expectedStagingPartitionGuid: String? = Phase2DeployGenerator.placeholderStagingGuid,
        win11PartitionGuid: String? = Phase2DeployGenerator.placeholderWin11Guid,
        winEspPartitionGuid: String? = Phase2DeployGenerator.placeholderWinEspGuid,
        el2VaultPartitionGuid: String? = Phase2DeployGenerator.placeholderVaultGuid,
        stubOsPartitionGuid: String? = Phase2DeployGenerator.placeholderStubGuid
    ) -> StagingInstallState {
        let physicalDisk = HardwareInspector.baseWholeDisk(from: plan.apfsPhysicalStore)
        return StagingInstallState(
            schemaVersion: 3,
            createdAt: Date(),
            socId: hardware?.socProfile.socId ?? "t8112",
            modelIdentifier: hardware?.modelIdentifier ?? "Mac",
            apfsPhysicalStore: plan.apfsPhysicalStore,
            physicalDisk: physicalDisk,
            targetVolumeName: plan.targetVolumeName,
            stagingVolumeName: plan.stagingVolumeName,
            stagingSizeBytes: plan.stagingBytes,
            win11SizeBytes: plan.win11Bytes,
            bootBinName: StubOSManager.bootBinName(forSocId: hardware?.socProfile.socId),
            bootProfile: options.bootProfile,
            el2FlagsHex: options.resolvedWinFlagsHex,
            expectedCompletionMarkerPath: completionMarkerFileName,
            expectedWinEspMarkerPath: winEspCompletionFlagRelativePath,
            cleanupPending: true,
            expectedStagingPartitionGuid: expectedStagingPartitionGuid,
            win11PartitionGuid: win11PartitionGuid,
            winEspPartitionGuid: winEspPartitionGuid,
            el2VaultPartitionGuid: options.provisionEl2Vault ? el2VaultPartitionGuid : nil,
            stubOsPartitionGuid: stubOsPartitionGuid
        )
    }

    public static func renderInstallStateJSON(_ state: StagingInstallState) throws -> String {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        encoder.dateEncodingStrategy = .iso8601
        let data = try encoder.encode(state)
        guard let text = String(data: data, encoding: .utf8) else {
            throw NSError(domain: "AsiWinStaging", code: 1, userInfo: [NSLocalizedDescriptionKey: "UTF-8 encoding failed"])
        }
        return text + "\n"
    }

    // MARK: - Windows First-Boot Completion Marker Script

    public static func renderFirstBootCompletionScript(state: StagingInstallState) -> String {
        """
        # AsiWin Windows 11 First-Boot Completion Marker Script
        # Writes completion markers onto ASIWIN_TMP and WINESP so macOS automatically reclaims ASIWIN_TMP.
        $ErrorActionPreference = 'SilentlyContinue'

        $payload = @{
            schemaVersion = 2
            completedAtUTC = (Get-Date).ToUniversalTime().ToString('o')
            socId = '\(state.socId)'
            apfsPhysicalStore = '\(state.apfsPhysicalStore)'
            stagingVolumeName = '\(state.stagingVolumeName)'
            status = 'installed'
        } | ConvertTo-Json -Depth 3

        # 1. Write ASIWIN_INSTALL_COMPLETE.json onto the ASIWIN_TMP staging partition
        $stagingVol = Get-Volume | Where-Object { $_.FileSystemLabel -eq '\(state.stagingVolumeName)' } | Select-Object -First 1
        if ($stagingVol -and $stagingVol.DriveLetter) {
            $outFile = "$($stagingVol.DriveLetter):\\\(completionMarkerFileName)"
            Set-Content -Path $outFile -Value $payload -Encoding UTF8
        }

        # 2. Also write fallback flag onto WINESP\\EFI\\ASIWIN\\install_complete.flag if mounted
        $winEspVol = Get-Volume | Where-Object { $_.FileSystemLabel -eq 'WINESP' } | Select-Object -First 1
        if ($winEspVol -and $winEspVol.DriveLetter) {
            $espDir = "$($winEspVol.DriveLetter):\\EFI\\ASIWIN"
            if (-not (Test-Path $espDir)) { New-Item -ItemType Directory -Path $espDir -Force | Out-Null }
            Set-Content -Path "$espDir\\install_complete.flag" -Value $payload -Encoding UTF8
        }
        """
    }

    // MARK: - macOS Post-Install Reclaim Helper Script (Zero Python3, GPT GUID Verified)

    public static func renderReclaimScript(
        apfsPhysicalStore: String,
        stagingVolumeName: String = StagingReclaimManager.stagingVolumeName,
        launchAgentLabel: String = StagingReclaimManager.launchAgentLabel,
        launchAgentPlistPath: String,
        launchDaemonPlistPath: String = StagingReclaimManager.launchDaemonPlistPath,
        logPath: String,
        expectedStagingGuid: String? = Phase2DeployGenerator.placeholderStagingGuid
    ) -> String {
        let safeStore = apfsPhysicalStore.trimmingCharacters(in: .whitespacesAndNewlines)
        let physicalDisk = HardwareInspector.baseWholeDisk(from: safeStore)
        let safeVol = stagingVolumeName.trimmingCharacters(in: .whitespacesAndNewlines)
        let bakedGuid = expectedStagingGuid.map { Phase2DeployGenerator.normalizeGuid($0) } ?? ""
        return """
        #!/usr/bin/env bash
        set -euo pipefail

        # AsiWin Safe Post-Install Staging Partition Reclaim Helper
        # Reclaims ONLY the temporary \(safeVol) partition on \(physicalDisk) back into APFS \(safeStore),
        # verifying BOTH exact volume label AND GPT Unique Partition GUID.
        # Strictly triggers ONLY on post-OOBE AsiWinHealthSvc completion markers (`ASIWIN_INSTALL_COMPLETE.json`
        # or `WINESP:/EFI/ASIWIN/install_complete.flag`), NEVER on WinPE pre-OOBE markers.
        # NEVER modifies Macintosh HD, WINESP, ASIWIN_EL2_VAULT, WIN11, AsiWin, Recovery, /System, /Preboot, or source/.

        MODE="auto"
        while [[ $# -gt 0 ]]; do
            case "$1" in
                --auto)    MODE="auto"; shift ;;
                --manual)  MODE="manual"; shift ;;
                --dry-run) MODE="dry-run"; shift ;;
                *)         echo "[asiwin-reclaim] Unknown argument: $1" >&2; exit 2 ;;
            esac
        done

        STAGING_VOL_NAME="\(safeVol)"
        APFS_STORE="\(safeStore)"
        PHYSICAL_DISK="\(physicalDisk)"
        AGENT_LABEL="\(launchAgentLabel)"
        AGENT_PLIST="\(launchAgentPlistPath)"
        DAEMON_PLIST="\(launchDaemonPlistPath)"
        LOG_FILE="\(logPath)"
        EXPECTED_STAGING_GUID="\(bakedGuid)"

        mkdir -p "$(dirname "$LOG_FILE")" 2>/dev/null || true

        log() {
            local ts
            ts="$(date -u +"%Y-%m-%dT%H:%M:%SZ")"
            printf '[%s] [asiwin-reclaim] %s\\n' "$ts" "$*" | tee -a "$LOG_FILE"
        }

        extract_json_guid() {
            local file="$1"
            local key="$2"
            [[ -f "$file" ]] || return 0
            /usr/bin/awk -v k="\\"$key\\"" '$0 ~ k { if (match($0, /[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}/)) { print toupper(substr($0, RSTART, RLENGTH)); exit } }' "$file" 2>/dev/null || true
        }

        cleanup_launch_items() {
            if [[ -f "$DAEMON_PLIST" ]]; then
                log "Unloading and removing LaunchDaemon $AGENT_LABEL ($DAEMON_PLIST)..."
                /bin/launchctl bootout system "$DAEMON_PLIST" 2>/dev/null || true
                /bin/rm -f "$DAEMON_PLIST" 2>/dev/null || true
            fi
            if [[ -f "$AGENT_PLIST" ]]; then
                log "Unloading and removing LaunchAgent $AGENT_LABEL ($AGENT_PLIST)..."
                /bin/launchctl bootout "gui/$(id -u)" "$AGENT_PLIST" 2>/dev/null || true
                /bin/rm -f "$AGENT_PLIST" 2>/dev/null || true
            fi
        }

        if [[ "$STAGING_VOL_NAME" != "ASIWIN_TMP" ]]; then
            log "SAFETY ABORT: Staging volume name must be strictly ASIWIN_TMP (got '$STAGING_VOL_NAME')."
            exit 1
        fi

        # Resolve the exact partition slice strictly on $PHYSICAL_DISK (NEVER scan unrelated external disks!)
        STAGING_DEV=""
        ALL_SLICES="$(/usr/sbin/diskutil list "$PHYSICAL_DISK" | /usr/bin/awk '/disk[0-9]+s[0-9]+$/ {print $NF}')"
        while IFS= read -r cand; do
            [[ -z "$cand" ]] && continue
            CAND_NAME="$(/usr/sbin/diskutil info "$cand" 2>/dev/null | /usr/bin/awk -F':' '/Volume Name:/ {sub(/^[ \\t]+/, "", $2); print toupper($2); exit}')"
            if [[ "$CAND_NAME" == "$STAGING_VOL_NAME" ]]; then
                STAGING_DEV="$cand"
                break
            fi
        done <<< "$ALL_SLICES"

        if [[ -z "$STAGING_DEV" ]]; then
            log "No $STAGING_VOL_NAME partition found on $PHYSICAL_DISK — nothing to reclaim."
            if [[ "$MODE" != "dry-run" ]]; then
                cleanup_launch_items
            fi
            exit 0
        fi

        # Hard safety verification via diskutil info (label + partition type + GPT Unique Partition GUID)
        INFO_TXT="$(/usr/sbin/diskutil info "$STAGING_DEV" 2>/dev/null || true)"
        VERIFIED_NAME="$(printf '%s\\n' "$INFO_TXT" | /usr/bin/awk -F':' '/Volume Name:/ {sub(/^[ \\t]+/, "", $2); print $2; exit}')"
        MOUNT_POINT="$(printf '%s\\n' "$INFO_TXT" | /usr/bin/awk -F':' '/Mount Point:/ {sub(/^[ \\t]+/, "", $2); print $2; exit}')"
        PART_TYPE="$(printf '%s\\n' "$INFO_TXT" | /usr/bin/awk -F':' '/Partition Type:/ {sub(/^[ \\t]+/, "", $2); print tolower($2); exit}')"
        ACTUAL_GUID="$(printf '%s\\n' "$INFO_TXT" | /usr/bin/awk -F':' '/Disk \\/ Partition UUID:/ {sub(/^[ \\t]+/, "", $2); print toupper($2); exit}')"

        if [[ "$VERIFIED_NAME" != "ASIWIN_TMP" ]]; then
            log "SAFETY ABORT: $STAGING_DEV volume name is '$VERIFIED_NAME', not ASIWIN_TMP."
            exit 1
        fi
        case "$STAGING_DEV" in
            disk0s1|disk0s2|disk0s3)
                log "SAFETY ABORT: Refusing to touch Apple Silicon system slice $STAGING_DEV."
                exit 1
                ;;
        esac
        if [[ "$STAGING_DEV" == "$APFS_STORE" ]]; then
            log "SAFETY ABORT: Staging device matches APFS physical store $APFS_STORE."
            exit 1
        fi
        case "$PART_TYPE" in
            *apfs*|*recovery*|*apple_boot*|*apple_hfs*|efi|*a51e1200-ba07-4f7d-8c2a-e127a0170001*)
                log "SAFETY ABORT: Refusing to erase protected partition type '$PART_TYPE' on $STAGING_DEV."
                exit 1
                ;;
        esac
        case "$VERIFIED_NAME" in
            "Macintosh HD"|"WIN11"|"WINESP"|"ASIWIN_EL2_VAULT"|"AsiWin"|"ASIWIN"|"Preboot"|"Recovery"|"VM"|"Data"|"System")
                log "SAFETY ABORT: Refusing to touch protected volume '$VERIFIED_NAME'."
                exit 1
                ;;
        esac

        # Cross-check GPT Unique Partition GUID against ASIWIN_DEPLOY.json / ASIWIN_INSTALL_STATE.json
        EFFECTIVE_MOUNT="${MOUNT_POINT:-/Volumes/ASIWIN_TMP}"
        DEPLOY_JSON="$EFFECTIVE_MOUNT/\(Phase2DeployGenerator.deployManifestFileName)"
        STATE_JSON="$EFFECTIVE_MOUNT/\(installStateFileName)"

        if [[ -z "$EXPECTED_STAGING_GUID" || "$EXPECTED_STAGING_GUID" == "\(Phase2DeployGenerator.placeholderStagingGuid)" ]]; then
            if [[ -f "$DEPLOY_JSON" ]]; then
                EXPECTED_STAGING_GUID="$(extract_json_guid "$DEPLOY_JSON" "asiWinTmpPartitionGuid")"
            fi
            if [[ ( -z "$EXPECTED_STAGING_GUID" || "$EXPECTED_STAGING_GUID" == "\(Phase2DeployGenerator.placeholderStagingGuid)" ) && -f "$STATE_JSON" ]]; then
                EXPECTED_STAGING_GUID="$(extract_json_guid "$STATE_JSON" "expectedStagingPartitionGuid")"
            fi
        fi
        WIN11_GUID="$(extract_json_guid "$DEPLOY_JSON" "win11PartitionGuid")"
        WINESP_GUID="$(extract_json_guid "$DEPLOY_JSON" "winEspPartitionGuid")"
        VAULT_GUID="$(extract_json_guid "$DEPLOY_JSON" "el2VaultPartitionGuid")"
        STUB_GUID="$(extract_json_guid "$DEPLOY_JSON" "asiWinStubPartitionGuid")"

        if [[ -n "$ACTUAL_GUID" ]]; then
            if [[ -n "$WIN11_GUID" && "$ACTUAL_GUID" == "$WIN11_GUID" ]] || \
               [[ -n "$WINESP_GUID" && "$ACTUAL_GUID" == "$WINESP_GUID" ]] || \
               [[ -n "$VAULT_GUID" && "$ACTUAL_GUID" == "$VAULT_GUID" ]] || \
               [[ -n "$STUB_GUID" && "$ACTUAL_GUID" == "$STUB_GUID" ]]; then
                log "SAFETY ABORT: $STAGING_DEV GUID ($ACTUAL_GUID) matches a protected WIN11/WINESP/ASIWIN_EL2_VAULT/AsiWin partition!"
                exit 1
            fi
        fi

        if [[ -n "$EXPECTED_STAGING_GUID" && "$EXPECTED_STAGING_GUID" != "\(Phase2DeployGenerator.placeholderStagingGuid)" ]]; then
            if [[ "$ACTUAL_GUID" != "$EXPECTED_STAGING_GUID" ]]; then
                log "SAFETY ABORT: $STAGING_DEV GUID ('$ACTUAL_GUID') does not match expected ASIWIN_TMP GUID ('$EXPECTED_STAGING_GUID')."
                exit 1
            fi
            log "Verified exact ASIWIN_TMP GPT Unique Partition GUID: $ACTUAL_GUID"
        fi

        # Check verified post-OOBE Windows health completion marker in --auto mode
        # (NEVER reclaim on premature WinPE pre-OOBE markers!)
        MARKER_FOUND=0
        if [[ -n "$MOUNT_POINT" && -f "$MOUNT_POINT/\(completionMarkerFileName)" ]]; then
            MARKER_FOUND=1
            log "Found verified post-OOBE completion marker at $MOUNT_POINT/\(completionMarkerFileName)."
        elif [[ -f "/Volumes/ASIWIN_TMP/\(completionMarkerFileName)" ]]; then
            MARKER_FOUND=1
            log "Found verified post-OOBE completion marker at /Volumes/ASIWIN_TMP/\(completionMarkerFileName)."
        elif [[ -f "/Volumes/WINESP/\(winEspCompletionFlagRelativePath)" ]]; then
            MARKER_FOUND=1
            log "Found verified post-OOBE completion flag at /Volumes/WINESP/\(winEspCompletionFlagRelativePath)."
        fi

        if [[ "$MODE" == "auto" && "$MARKER_FOUND" -eq 0 ]]; then
            log "Waiting for verified AsiWinHealthSvc completion marker on $STAGING_DEV ($STAGING_VOL_NAME). Skipping reclaim for now."
            exit 0
        fi

        if [[ "$MODE" == "dry-run" ]]; then
            log "[DRY-RUN] Would run: /usr/sbin/diskutil eraseVolume free none $STAGING_DEV"
            log "[DRY-RUN] Would run: /usr/sbin/diskutil apfs resizeContainer $APFS_STORE 0"
            log "[DRY-RUN] Would unload and remove LaunchDaemon/LaunchAgent: $DAEMON_PLIST / $AGENT_PLIST"
            exit 0
        fi

        log "Erasing ONLY temporary staging partition $STAGING_DEV ($STAGING_VOL_NAME, GUID=${ACTUAL_GUID:-unknown})..."
        /usr/sbin/diskutil eraseVolume free none "$STAGING_DEV"

        log "Expanding macOS APFS container $APFS_STORE to reclaim all freed space..."
        /usr/sbin/diskutil apfs resizeContainer "$APFS_STORE" 0

        cleanup_launch_items

        log "Reclaim complete: $STAGING_VOL_NAME space returned to macOS ($APFS_STORE). Macintosh HD, WINESP, ASIWIN_EL2_VAULT, WIN11, AsiWin, and Recovery untouched."
        """
    }

    // MARK: - LaunchDaemon (Root) & LaunchAgent (Fallback) Plist Generators

    public static func renderLaunchDaemonPlist(
        label: String = StagingReclaimManager.launchDaemonLabel,
        scriptPath: String = StagingReclaimManager.privilegedReclaimScriptPath,
        logPath: String = StagingReclaimManager.privilegedReclaimLogPath
    ) throws -> String {
        let dict: [String: Any] = [
            "Label": label,
            "ProgramArguments": ["/bin/bash", scriptPath, "--auto"],
            "UserName": "root",
            "RunAtLoad": true,
            "StartInterval": 300,
            "StandardOutPath": logPath,
            "StandardErrorPath": logPath
        ]
        let plistData = try PropertyListSerialization.data(
            fromPropertyList: dict,
            format: .xml,
            options: 0
        )
        guard let xml = String(data: plistData, encoding: .utf8) else {
            throw NSError(domain: "AsiWinStaging", code: 3, userInfo: [NSLocalizedDescriptionKey: "Failed to encode LaunchDaemon XML plist"])
        }
        return xml
    }

    public static func renderLaunchAgentPlist(
        label: String = StagingReclaimManager.launchAgentLabel,
        scriptPath: String,
        logPath: String
    ) throws -> String {
        let dict: [String: Any] = [
            "Label": label,
            "ProgramArguments": ["/bin/bash", scriptPath, "--auto"],
            "RunAtLoad": true,
            "StartInterval": 300,
            "StandardOutPath": logPath,
            "StandardErrorPath": logPath
        ]
        let plistData = try PropertyListSerialization.data(
            fromPropertyList: dict,
            format: .xml,
            options: 0
        )
        guard let xml = String(data: plistData, encoding: .utf8) else {
            throw NSError(domain: "AsiWinStaging", code: 2, userInfo: [NSLocalizedDescriptionKey: "Failed to encode LaunchAgent XML plist"])
        }
        return xml
    }

    // MARK: - Materialize Support Artifacts (Live Mode or Temp-Dir Unit Tests ONLY)

    public static func installSupportArtifacts(
        hardware: HardwareSnapshot?,
        plan: PartitionPlan,
        options: InstallOptions,
        image: WindowsImageInfo? = nil,
        identity: IODeviceTreeIdentity? = nil,
        bootBinSourceURL: URL? = nil,
        homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser,
        stagingMetaDirectory: URL
    ) throws -> InstalledStagingArtifacts {
        let fm = FileManager.default

        let supportDir = supportDirectoryURL(homeDirectory: homeDirectory)
        let agentsDir = launchAgentsDirectoryURL(homeDirectory: homeDirectory)
        let logURL = reclaimLogURL(homeDirectory: homeDirectory)
        let logDir = logURL.deletingLastPathComponent()
        let stubMetaDir = stagingMetaDirectory.appendingPathComponent("stub", isDirectory: true)
        let recoveryMetaDir = stagingMetaDirectory.appendingPathComponent("recovery", isDirectory: true)

        try fm.createDirectory(at: supportDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: agentsDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: logDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: stagingMetaDirectory, withIntermediateDirectories: true)
        try fm.createDirectory(at: stubMetaDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: recoveryMetaDir, withIntermediateDirectories: true)

        let scriptURL = reclaimScriptURL(homeDirectory: homeDirectory)
        let plistURL = launchAgentPlistURL(homeDirectory: homeDirectory)

        let state = makeInstallState(hardware: hardware, plan: plan, options: options)
        let stateJSON = try renderInstallStateJSON(state)
        let firstBootPS1 = renderFirstBootCompletionScript(state: state)
        let reclaimScript = renderReclaimScript(
            apfsPhysicalStore: plan.apfsPhysicalStore,
            stagingVolumeName: plan.stagingVolumeName,
            launchAgentLabel: launchAgentLabel,
            launchAgentPlistPath: plistURL.path,
            launchDaemonPlistPath: launchDaemonPlistPath,
            logPath: logURL.path,
            expectedStagingGuid: Phase2DeployGenerator.placeholderStagingGuid
        )
        let privilegedReclaimScript = renderReclaimScript(
            apfsPhysicalStore: plan.apfsPhysicalStore,
            stagingVolumeName: plan.stagingVolumeName,
            launchAgentLabel: launchDaemonLabel,
            launchAgentPlistPath: plistURL.path,
            launchDaemonPlistPath: launchDaemonPlistPath,
            logPath: privilegedReclaimLogPath,
            expectedStagingGuid: Phase2DeployGenerator.placeholderStagingGuid
        )
        let launchAgentPlist = try renderLaunchAgentPlist(
            label: launchAgentLabel,
            scriptPath: scriptURL.path,
            logPath: logURL.path
        )
        let launchDaemonPlist = try renderLaunchDaemonPlist(
            label: launchDaemonLabel,
            scriptPath: privilegedReclaimScriptPath,
            logPath: privilegedReclaimLogPath
        )

        // Generate Phase-2 WinPE deploy manifest (ASIWIN_DEPLOY.json v3 — ZERO passwords!),
        // .ps1 + pure-WinPE .cmd deployers, Unattend.xml (with optional UTF-16LE Base64 password),
        // SetupComplete.cmd, AsiWinHealthSvc.ps1, asiwin_patch_specialize.ps1, startnet.cmd
        let deployManifest = Phase2DeployGenerator.makeDeployManifest(
            hardware: hardware,
            image: image,
            options: options,
            identity: identity
        )
        let deployJSON = try Phase2DeployGenerator.renderDeployManifestJSON(deployManifest)
        let phase2Script = Phase2DeployGenerator.renderPhase2WinPEDeployScript(manifest: deployManifest)
        let phase2CmdScript = Phase2DeployGenerator.renderPhase2WinPEDeployCmd(manifest: deployManifest)
        let unattendXml = Phase2DeployGenerator.renderUnattendXml(
            manifest: deployManifest,
            password: options.windowsSetupConfig.password
        )
        let startnetCmd = Phase2DeployGenerator.renderWinPEStartnetCmd()
        let setupCompleteCmd = Phase2DeployGenerator.renderSetupCompleteCmd(manifest: deployManifest)
        let healthSvcScript = Phase2DeployGenerator.renderHealthServiceScript(manifest: deployManifest, state: state)
        let specializePatcherScript = SpecializeXmlPatcher.renderStandaloneWinPEPatcherScript()

        // Generate EL2 boot.cfg, A/B boot_slots.json & 4096-byte initial ASIVAULT header
        let bootCfgSpec = BootConfigGenerator.makeBootConfigSpec(
            hardware: hardware,
            options: options,
            vaultGuid: Phase2DeployGenerator.placeholderVaultGuid
        )
        let bootCfgText = BootConfigGenerator.renderBootCfg(bootCfgSpec)
        let bootSlotsManifest = BootConfigGenerator.makeBootSlotsManifest(
            profile: options.bootProfile,
            bootBinSourceURL: bootBinSourceURL
        )
        let bootSlotsJSON = try BootConfigGenerator.renderBootSlotsJSON(bootSlotsManifest)
        let vaultInitData = BootConfigGenerator.renderInitialVaultHeader(
            socId: bootCfgSpec.socId,
            boardId: bootCfgSpec.boardId
        )

        // Generate AsiWin APFS Stub OS metadata & /Volumes/AsiWin/setup_1tr.sh
        // (Blocks hollow APFS stub creation on macOS 26+ unless options.confirmRealMacOSVolumeGroup is true.)
        var supportedModels = StubOSManager.defaultSupportedModels
        if let model = hardware?.modelIdentifier, !model.isEmpty, !supportedModels.contains(model) {
            supportedModels.append(model)
        }
        _ = try StubOSManager.materializeStubOSFiles(
            at: stubMetaDir,
            bootBinName: state.bootBinName,
            socId: state.socId,
            macOSVersion: hardware?.macOSVersion ?? "15.2",
            macOSBuild: hardware?.macOSBuild ?? "24C101",
            supportedModels: supportedModels,
            winFlagsHex: options.resolvedWinFlagsHex,
            bootBinSourceURL: bootBinSourceURL,
            confirmRealVolumeGroup: options.confirmRealMacOSVolumeGroup
        )

        // Materialize RecoveryApp install-config.json & Mach-O Stage-1 payload (macOS 26+ / M4 CTXR)
        let recoveryArtifacts = try StubOSManager.materializeRecoveryAppPayload(
            at: recoveryMetaDir,
            socId: state.socId,
            bootBinSourceURL: bootBinSourceURL,
            espPartitionGuid: Phase2DeployGenerator.placeholderWinEspGuid,
            volumeName: plan.stubOsVolumeName
        )

        try reclaimScript.write(to: scriptURL, atomically: true, encoding: .utf8)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: scriptURL.path)

        try launchAgentPlist.write(to: plistURL, atomically: true, encoding: .utf8)
        try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: plistURL.path)

        let privScriptMetaURL = stagingMetaDirectory.appendingPathComponent(reclaimScriptFileName)
        let daemonPlistMetaURL = stagingMetaDirectory.appendingPathComponent(launchDaemonPlistFileName)
        let stateURL = stagingMetaDirectory.appendingPathComponent(installStateFileName)
        let pendingURL = stagingMetaDirectory.appendingPathComponent(cleanupPendingMarkerName)
        let ps1URL = stagingMetaDirectory.appendingPathComponent(firstBootScriptFileName)
        let deployURL = stagingMetaDirectory.appendingPathComponent(Phase2DeployGenerator.deployManifestFileName)
        let phase2URL = stagingMetaDirectory.appendingPathComponent(Phase2DeployGenerator.phase2ScriptFileName)
        let phase2CmdURL = stagingMetaDirectory.appendingPathComponent(Phase2DeployGenerator.phase2CmdScriptFileName)
        let unattendURL = stagingMetaDirectory.appendingPathComponent(Phase2DeployGenerator.unattendXmlFileName)
        let startnetURL = stagingMetaDirectory.appendingPathComponent(Phase2DeployGenerator.startnetCmdFileName)
        let setupCompleteURL = stagingMetaDirectory.appendingPathComponent(Phase2DeployGenerator.setupCompleteCmdFileName)
        let healthSvcURL = stagingMetaDirectory.appendingPathComponent(Phase2DeployGenerator.healthServiceScriptFileName)
        let spPatcherURL = stagingMetaDirectory.appendingPathComponent(SpecializeXmlPatcher.standalonePatcherScriptFileName)
        let bootCfgURL = stagingMetaDirectory.appendingPathComponent(BootConfigGenerator.bootCfgFileName)
        let bootSlotsURL = stagingMetaDirectory.appendingPathComponent(BootConfigGenerator.bootSlotsFileName)
        let vaultInitURL = stagingMetaDirectory.appendingPathComponent(BootConfigGenerator.vaultInitImageFileName)

        try privilegedReclaimScript.write(to: privScriptMetaURL, atomically: true, encoding: .utf8)
        try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: privScriptMetaURL.path)
        try launchDaemonPlist.write(to: daemonPlistMetaURL, atomically: true, encoding: .utf8)
        try fm.setAttributes([.posixPermissions: 0o644], ofItemAtPath: daemonPlistMetaURL.path)

        try stateJSON.write(to: stateURL, atomically: true, encoding: .utf8)
        try "pending=true\ncreated=\(ISO8601DateFormatter().string(from: state.createdAt))\n".write(
            to: pendingURL,
            atomically: true,
            encoding: .utf8
        )
        try firstBootPS1.write(to: ps1URL, atomically: true, encoding: .utf8)
        try deployJSON.write(to: deployURL, atomically: true, encoding: .utf8)
        try phase2Script.write(to: phase2URL, atomically: true, encoding: .utf8)
        try phase2CmdScript.write(to: phase2CmdURL, atomically: true, encoding: .utf8)
        try unattendXml.write(to: unattendURL, atomically: true, encoding: .utf8)
        try startnetCmd.write(to: startnetURL, atomically: true, encoding: .utf8)
        try setupCompleteCmd.write(to: setupCompleteURL, atomically: true, encoding: .utf8)
        try healthSvcScript.write(to: healthSvcURL, atomically: true, encoding: .utf8)
        try specializePatcherScript.write(to: spPatcherURL, atomically: true, encoding: .utf8)
        try bootCfgText.write(to: bootCfgURL, atomically: true, encoding: .utf8)
        try bootSlotsJSON.write(to: bootSlotsURL, atomically: true, encoding: .utf8)
        try vaultInitData.write(to: vaultInitURL, options: .atomic)

        return InstalledStagingArtifacts(
            reclaimScriptURL: scriptURL,
            privilegedReclaimScriptMetaURL: privScriptMetaURL,
            launchAgentPlistURL: plistURL,
            launchDaemonPlistMetaURL: daemonPlistMetaURL,
            stateJSONURL: stateURL,
            cleanupPendingURL: pendingURL,
            firstBootScriptURL: ps1URL,
            deployManifestURL: deployURL,
            phase2DeployScriptURL: phase2URL,
            phase2DeployCmdScriptURL: phase2CmdURL,
            unattendXmlURL: unattendURL,
            startnetCmdURL: startnetURL,
            setupCompleteCmdURL: setupCompleteURL,
            healthServiceScriptURL: healthSvcURL,
            specializePatcherScriptURL: spPatcherURL,
            bootCfgURL: bootCfgURL,
            bootSlotsURL: bootSlotsURL,
            vaultInitImageURL: vaultInitURL,
            recoveryInstallConfigURL: recoveryArtifacts.installConfigURL,
            stubMetaDirectoryURL: stubMetaDir
        )
    }
}
