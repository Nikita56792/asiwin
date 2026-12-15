<#
.SYNOPSIS
    AsiWin User-Consent Crash-Only Blackbox & System Diagnostic Collector.

.DESCRIPTION
    Generates an opt-in diagnostic archive `asiwin-diag-report-<timestamp>.zip`
    for troubleshooting Native Windows 11 ARM64 on Apple Silicon (M1 / M2 / M4 / M4 Max).

    Collected items (allowlist-only):
      - ESP \EFI\ASIWIN\last_crash.bin (Crash-only RAMOOPS blackbox dump)
      - ESP \EFI\ASIWIN\boot.cfg & \EFI\ASIWIN\boot_slots.json
      - C:\AsiWin\health_report.json & C:\Windows\Logs\AsiWinBootGuard.log
      - HKLM:\SOFTWARE\AsiWin\BootGuard metadata
      - Up to 3 most recent kernel minidumps from C:\Windows\Minidump\*.dmp
      - PnP device status for Apple* / APPL* / APG* / MSFT0101 / Broadcom devices
      - WDDM / AGX refusal & TDR counters from GraphicsDrivers & display registry keys
      - BCD boot configuration summary (bcdedit /enum all + 250000f0/250000f4)
      - TPM / BitLocker / Secure Boot / DeviceGuard status
        (Confirm-SecureBootUEFI, Get-Tpm, manage-bde -status)

    STRICT PRIVACY & SECRET FILTER:
      - Explicit user consent is REQUIRED (interactive confirmation or -AcceptConsent).
      - NEVER collects credentials, password hashes, LSASS dumps, SAM/SECURITY hives,
        BitLocker recovery keys (manage-bde -protectors -get is NEVER invoked),
        browser data, SSH keys, or user documents.
      - Anonymization is ON by default (-Anonymize:$true): redacts hostname,
        username, raw BIOS/board/disk serial numbers, machine UUID, and MAC addresses.
      - Always scrubs BitLocker 48-digit recovery password patterns, PEM private keys,
        and generic password/token/secret fields across all collected text/JSON files.

.EXAMPLE
    # Interactive user-consent collection with anonymization ON (default)
    powershell.exe -ExecutionPolicy Bypass -File .\asiwin_diag_bundle.ps1

.EXAMPLE
    # Non-interactive consented collection to a specific folder
    powershell.exe -ExecutionPolicy Bypass -File .\asiwin_diag_bundle.ps1 -AcceptConsent -OutputDir C:\AsiWin\Diagnostics

.EXAMPLE
    # Include unredacted hostname/serial (still scrubs secrets & recovery keys)
    powershell.exe -ExecutionPolicy Bypass -File .\asiwin_diag_bundle.ps1 -AcceptConsent -Anonymize:$false
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $false)]
    [string]$OutputDir = "",

    [Parameter(Mandatory = $false)]
    [string]$OutputPath = "",

    [Parameter(Mandatory = $false)]
    [Alias("Consent", "Yes")]
    [switch]$AcceptConsent,

    [Parameter(Mandatory = $false)]
    [switch]$Anonymize = $true,

    [Parameter(Mandatory = $false)]
    [ValidateRange(0, 3)]
    [int]$MaxMinidumps = 3,

    [Parameter(Mandatory = $false)]
    [switch]$SkipMinidumps,

    [Parameter(Mandatory = $false)]
    [string]$EspDrive = ""
)

$ErrorActionPreference = "Stop"

$script:CollectorVersion = "1.0.0"
$script:RedactionsApplied = 0
$script:BlockedKeyMatches = 0
$script:SecretPropNameRegex = '(?i)(password|passwd|pwd|secret|token|apikey|api_key|credential|recovery|ownerauth|bitlockerkey|fve|privatekey|ntlm|sam|securityhive)'
$script:BitLockerRecoveryRegex = '\b\d{6}(?:-\d{6}){7}\b'
$script:GenericSecretKvRegex = '(?i)\b(password|passwd|pwd|secret|token|apikey|api_key|recoverykey|recovery_password|bearer|authorization|private_key)\s*([:=])\s*([^\s,;"]+)'
$script:PemPrivateKeyRegex = '-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----[\s\S]*?-----END [A-Z0-9 ]*PRIVATE KEY-----'
$script:MacAddressRegex = '(?i)\b(?:[0-9a-f]{2}[:-]){5}[0-9a-f]{2}\b'

function Write-DiagStep([string]$Message) {
    Write-Host "[AsiWin-Diag] $Message" -ForegroundColor Cyan
}

function Write-DiagWarn([string]$Message) {
    Write-Host "[AsiWin-Diag] WARN: $Message" -ForegroundColor Yellow
}

function Request-UserConsent([bool]$AnonEnabled) {
    if ($AcceptConsent) {
        return $true
    }
    Write-Host ""
    Write-Host "=======================================================================" -ForegroundColor Cyan
    Write-Host " AsiWin Crash-Only Blackbox & System Diagnostic Collector" -ForegroundColor Cyan
    Write-Host "=======================================================================" -ForegroundColor Cyan
    Write-Host "This tool will collect ONLY diagnostic telemetry into a local ZIP file:"
    Write-Host "  + ESP \EFI\ASIWIN\last_crash.bin, boot.cfg, boot_slots.json"
    Write-Host "  + C:\AsiWin\health_report.json & C:\Windows\Logs\AsiWinBootGuard.log"
    if (-not $SkipMinidumps -and $MaxMinidumps -gt 0) {
        Write-Host "  + Up to $MaxMinidumps latest kernel minidumps from C:\Windows\Minidump\*.dmp"
    }
    Write-Host "  + Apple*/MSFT0101 PnP status, WDDM/AGX refusal/TDR registry counters"
    Write-Host "  + BCD summary, Secure Boot, TPM status, and BitLocker status (NO keys)"
    Write-Host ""
    Write-Host "STRICT PRIVACY GUARANTEE (NEVER COLLECTED):" -ForegroundColor Green
    Write-Host "  - NO credentials, password hashes, SAM/SECURITY hives, or LSASS dumps"
    Write-Host "  - NO BitLocker recovery keys (manage-bde -protectors -get is NEVER run)"
    Write-Host "  - NO user documents, browser profiles, Wi-Fi passwords, or SSH keys"
    if ($AnonEnabled) {
        Write-Host "  - Anonymize=ON: hostname, username, raw serials, UUID & MACs redacted" -ForegroundColor Green
    } else {
        Write-Host "  - Anonymize=OFF: hostname/serials kept (secrets/keys STILL scrubbed)" -ForegroundColor Yellow
    }
    Write-Host ""

    if (-not [Environment]::UserInteractive) {
        Write-Error "Non-interactive session requires explicit -AcceptConsent switch to collect diagnostics."
        return $false
    }

    $answer = Read-Host "Do you consent to collect this local diagnostic archive? [y/N]"
    if ($answer -match '^(?i)y(es)?$') {
        return $true
    }
    Write-Host "[AsiWin-Diag] Collection cancelled by user (no files written)." -ForegroundColor Yellow
    return $false
}

function Build-AnonymizeMap([bool]$AnonEnabled) {
    $map = @{
        Hostnames = @()
        Usernames = @()
        Serials   = @()
        Uuids     = @()
    }
    if (-not $AnonEnabled) {
        return $map
    }

    $hosts = New-Object System.Collections.Generic.HashSet[string] ([System.StringComparer]::OrdinalIgnoreCase)
    if ($env:COMPUTERNAME -and $env:COMPUTERNAME.Length -ge 2) { [void]$hosts.Add($env:COMPUTERNAME) }
    try {
        $dnsHost = [System.Net.Dns]::GetHostName()
        if ($dnsHost -and $dnsHost.Length -ge 2) { [void]$hosts.Add($dnsHost) }
    } catch {}
    $map.Hostnames = @($hosts)

    $users = New-Object System.Collections.Generic.HashSet[string] ([System.StringComparer]::OrdinalIgnoreCase)
    if ($env:USERNAME -and $env:USERNAME.Length -ge 2 -and $env:USERNAME -notin @("SYSTEM", "LOCAL SERVICE", "NETWORK SERVICE")) {
        [void]$users.Add($env:USERNAME)
    }
    $map.Usernames = @($users)

    # Query local hardware serials/UUID purely in-memory so they can be redacted from every output file
    $serials = New-Object System.Collections.Generic.HashSet[string] ([System.StringComparer]::OrdinalIgnoreCase)
    $uuids = New-Object System.Collections.Generic.HashSet[string] ([System.StringComparer]::OrdinalIgnoreCase)
    $cimQueries = @(
        @{ Class = "Win32_BIOS"; Prop = "SerialNumber"; Target = "serial" },
        @{ Class = "Win32_BaseBoard"; Prop = "SerialNumber"; Target = "serial" },
        @{ Class = "Win32_SystemEnclosure"; Prop = "SerialNumber"; Target = "serial" },
        @{ Class = "Win32_DiskDrive"; Prop = "SerialNumber"; Target = "serial" },
        @{ Class = "Win32_ComputerSystemProduct"; Prop = "IdentifyingNumber"; Target = "serial" },
        @{ Class = "Win32_ComputerSystemProduct"; Prop = "UUID"; Target = "uuid" }
    )
    foreach ($q in $cimQueries) {
        try {
            $objs = @(Get-CimInstance -ClassName $q.Class -ErrorAction SilentlyContinue)
            foreach ($o in $objs) {
                $val = [string]($o.($q.Prop))
                if (-not $val) { continue }
                $clean = $val.Trim()
                if ($clean.Length -lt 5) { continue }
                if ($clean -match '^(?i)(none|default|to be filled|00000000|ffffffff|unknown|n/a)$') { continue }
                if ($q.Target -eq "uuid") {
                    [void]$uuids.Add($clean)
                } else {
                    [void]$serials.Add($clean)
                }
            }
        } catch {}
    }
    $map.Serials = @($serials)
    $map.Uuids = @($uuids)
    return $map
}

function Invoke-PrivacyRedaction([string]$Text, [hashtable]$AnonMap, [bool]$AnonEnabled) {
    if ($null -eq $Text -or $Text.Length -eq 0) {
        return ""
    }
    $out = $Text

    # 1. Always scrub BitLocker 48-digit recovery passwords, PEM private keys, and secret KV pairs
    $mBit = [regex]::Matches($out, $script:BitLockerRecoveryRegex)
    if ($mBit.Count -gt 0) {
        $script:RedactionsApplied += $mBit.Count
        $out = [regex]::Replace($out, $script:BitLockerRecoveryRegex, "<REDACTED_BITLOCKER_KEY>")
    }

    $mPem = [regex]::Matches($out, $script:PemPrivateKeyRegex)
    if ($mPem.Count -gt 0) {
        $script:RedactionsApplied += $mPem.Count
        $out = [regex]::Replace($out, $script:PemPrivateKeyRegex, "<REDACTED_PRIVATE_KEY>")
    }

    $mKv = [regex]::Matches($out, $script:GenericSecretKvRegex)
    if ($mKv.Count -gt 0) {
        $script:RedactionsApplied += $mKv.Count
        $out = [regex]::Replace($out, $script:GenericSecretKvRegex, '$1$2<REDACTED_SECRET>')
    }

    if (-not $AnonEnabled) {
        return $out
    }

    # 2. Redact known raw hardware serials & UUIDs
    foreach ($ser in $AnonMap.Serials) {
        $pat = [regex]::Escape($ser)
        $cnt = [regex]::Matches($out, $pat, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase).Count
        if ($cnt -gt 0) {
            $script:RedactionsApplied += $cnt
            $out = [regex]::Replace($out, $pat, "<REDACTED_SERIAL>", [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)
        }
    }
    foreach ($u in $AnonMap.Uuids) {
        $pat = [regex]::Escape($u)
        $cnt = [regex]::Matches($out, $pat, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase).Count
        if ($cnt -gt 0) {
            $script:RedactionsApplied += $cnt
            $out = [regex]::Replace($out, $pat, "<REDACTED_UUID>", [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)
        }
    }

    # 3. Redact explicit serial-number / ECID / die-id key-value fields even if not in WMI
    $serialFieldPat = '(?i)\b(serial[_-]?number|board[_-]?serial|ecid|die[_-]?id)\s*([:=])\s*("?)([A-Za-z0-9_-]{6,})\3'
    $mSf = [regex]::Matches($out, $serialFieldPat)
    if ($mSf.Count -gt 0) {
        $script:RedactionsApplied += $mSf.Count
        $out = [regex]::Replace($out, $serialFieldPat, '$1$2$3<REDACTED_SERIAL>$3')
    }

    # 4. Redact hostname and username paths
    foreach ($hn in $AnonMap.Hostnames) {
        $pat = '(?i)\b' + [regex]::Escape($hn) + '\b'
        $cnt = [regex]::Matches($out, $pat).Count
        if ($cnt -gt 0) {
            $script:RedactionsApplied += $cnt
            $out = [regex]::Replace($out, $pat, "<REDACTED_HOST>")
        }
    }
    $out = [regex]::Replace($out, '(?i)([A-Za-z]:\\Users\\)([^\\/\s"''<>]+)', '$1<REDACTED_USER>')
    foreach ($un in $AnonMap.Usernames) {
        $pat = '(?i)\b' + [regex]::Escape($un) + '\b'
        $cnt = [regex]::Matches($out, $pat).Count
        if ($cnt -gt 0) {
            $script:RedactionsApplied += $cnt
            $out = [regex]::Replace($out, $pat, "<REDACTED_USER>")
        }
    }

    # 5. Redact MAC addresses
    $mMac = [regex]::Matches($out, $script:MacAddressRegex)
    if ($mMac.Count -gt 0) {
        $script:RedactionsApplied += $mMac.Count
        $out = [regex]::Replace($out, $script:MacAddressRegex, "<REDACTED_MAC>")
    }

    return $out
}

function Write-SanitizedTextFile([string]$Path, [string]$Content, [hashtable]$AnonMap, [bool]$AnonEnabled) {
    $dir = Split-Path -Parent $Path
    if ($dir -and -not (Test-Path -LiteralPath $dir)) {
        New-Item -ItemType Directory -Path $dir -Force | Out-Null
    }
    $clean = Invoke-PrivacyRedaction -Text $Content -AnonMap $AnonMap -AnonEnabled $AnonEnabled
    Set-Content -LiteralPath $Path -Value $clean -Encoding UTF8
}

function Write-SanitizedJsonFile([string]$Path, $Object, [hashtable]$AnonMap, [bool]$AnonEnabled) {
    $json = $Object | ConvertTo-Json -Depth 8
    Write-SanitizedTextFile -Path $Path -Content $json -AnonMap $AnonMap -AnonEnabled $AnonEnabled
}

function Read-SafeRegistryKey([string]$RegPath) {
    if (-not (Test-Path -LiteralPath $RegPath)) {
        return $null
    }
    $result = [ordered]@{}
    try {
        $item = Get-ItemProperty -LiteralPath $RegPath -ErrorAction Stop
        foreach ($prop in $item.PSObject.Properties) {
            if ($prop.Name -in @("PSPath", "PSParentPath", "PSChildName", "PSDrive", "PSProvider")) {
                continue
            }
            if ($prop.Name -match $script:SecretPropNameRegex) {
                $script:BlockedKeyMatches++
                $result[$prop.Name] = "<BLOCKED_SECRET_KEY>"
                continue
            }
            $val = $prop.Value
            if ($val -is [byte[]]) {
                if ($val.Length -le 64) {
                    $result[$prop.Name] = "hex:" + (($val | ForEach-Object { $_.ToString("x2") }) -join "")
                } else {
                    $result[$prop.Name] = "<binary length=$($val.Length)>"
                }
            } else {
                $result[$prop.Name] = $val
            }
        }
    } catch {
        $result["_error"] = $_.Exception.Message
    }
    return $result
}

function Get-UnusedDriveLetter {
    $used = @((Get-PSDrive -PSProvider FileSystem).Name | ForEach-Object { $_.ToUpperInvariant() })
    foreach ($candidate in @("S", "T", "U", "V", "W", "Y", "Z", "R", "Q", "P")) {
        if ($candidate -notin $used) {
            return $candidate
        }
    }
    return ""
}

function Mount-WinEspSafe([string]$OverrideDrive) {
    $info = @{
        DriveLetter = ""
        MountedByUs = $false
        Partition   = $null
        Source      = "none"
    }

    if ($OverrideDrive) {
        $dl = $OverrideDrive.Trim().TrimEnd('\', ':').ToUpperInvariant()
        if (Test-Path -LiteralPath "${dl}:\") {
            $info.DriveLetter = $dl
            $info.Source = "override"
            return $info
        }
        Write-DiagWarn "Specified -EspDrive '${OverrideDrive}' is not accessible."
        return $info
    }

    # 1. Prefer already-mounted volume labeled WINESP
    try {
        $vol = Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.FileSystemLabel -eq "WINESP" } | Select-Object -First 1
        if ($vol) {
            if ($vol.DriveLetter) {
                $info.DriveLetter = ([string]$vol.DriveLetter).ToUpperInvariant()
                $info.Source = "winesp-existing"
                return $info
            }
            $part = Get-Partition -ErrorAction SilentlyContinue | Where-Object { $_.AccessPaths -contains $vol.UniqueId } | Select-Object -First 1
            if ($part) {
                $free = Get-UnusedDriveLetter
                if ($free) {
                    Add-PartitionAccessPath -DiskNumber $part.DiskNumber -PartitionNumber $part.PartitionNumber -AccessPath "${free}:\" -ErrorAction Stop
                    $info.DriveLetter = $free
                    $info.MountedByUs = $true
                    $info.Partition = $part
                    $info.Source = "winesp-temp-mount"
                    return $info
                }
            }
        }
    } catch {
        Write-DiagWarn "WINESP volume lookup warning: $($_.Exception.Message)"
    }

    # 2. Fallback: find EFI System Partition containing \EFI\ASIWIN or \EFI\Microsoft\Boot\BCD
    $espTypeGuid = "{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}"
    try {
        $espParts = @(Get-Partition -ErrorAction SilentlyContinue | Where-Object { $_.GptType -and $_.GptType.ToLowerInvariant() -eq $espTypeGuid })
        foreach ($p in $espParts) {
            if ($p.DriveLetter) {
                $dl = ([string]$p.DriveLetter).ToUpperInvariant()
                if ((Test-Path -LiteralPath "${dl}:\EFI\ASIWIN") -or (Test-Path -LiteralPath "${dl}:\EFI\Microsoft\Boot\BCD")) {
                    $info.DriveLetter = $dl
                    $info.Source = "esp-existing"
                    return $info
                }
            } else {
                $free = Get-UnusedDriveLetter
                if (-not $free) { break }
                $mounted = $false
                try {
                    Add-PartitionAccessPath -DiskNumber $p.DiskNumber -PartitionNumber $p.PartitionNumber -AccessPath "${free}:\" -ErrorAction Stop
                    $mounted = $true
                    if ((Test-Path -LiteralPath "${free}:\EFI\ASIWIN") -or (Test-Path -LiteralPath "${free}:\EFI\Microsoft\Boot\BCD")) {
                        $info.DriveLetter = $free
                        $info.MountedByUs = $true
                        $info.Partition = $p
                        $info.Source = "esp-temp-mount"
                        return $info
                    }
                } catch {}
                if ($mounted) {
                    try {
                        Remove-PartitionAccessPath -DiskNumber $p.DiskNumber -PartitionNumber $p.PartitionNumber -AccessPath "${free}:\" -ErrorAction SilentlyContinue
                    } catch {}
                }
            }
        }
    } catch {
        Write-DiagWarn "EFI System Partition probe warning: $($_.Exception.Message)"
    }

    return $info
}

function Dismount-WinEspSafe([hashtable]$EspInfo) {
    if (-not $EspInfo -or -not $EspInfo.MountedByUs -or -not $EspInfo.DriveLetter) {
        return
    }
    try {
        if ($EspInfo.Partition) {
            Remove-PartitionAccessPath -DiskNumber $EspInfo.Partition.DiskNumber -PartitionNumber $EspInfo.Partition.PartitionNumber -AccessPath "$($EspInfo.DriveLetter):\" -ErrorAction SilentlyContinue
        } else {
            & mountvol.exe "$($EspInfo.DriveLetter):" /D 2>&1 | Out-Null
        }
    } catch {
        Write-DiagWarn "Failed to release temporary ESP mount $($EspInfo.DriveLetter):: $($_.Exception.Message)"
    }
}

# ===========================================================================
# Main Entrypoint
# ===========================================================================
$isAnon = [bool]$Anonymize

if (-not (Request-UserConsent -AnonEnabled $isAnon)) {
    exit 2
}

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator
)
if (-not $isAdmin) {
    Write-DiagWarn "Not running as Administrator: ESP mount, BCD, TPM, and BitLocker queries may be partial."
}

$utcStamp = (Get-Date).ToUniversalTime().ToString("yyyyMMdd-HHmmssZ")
if ($OutputPath) {
    $zipPath = $OutputPath
    $zipParent = Split-Path -Parent $zipPath
    if ($zipParent -and -not (Test-Path -LiteralPath $zipParent)) {
        New-Item -ItemType Directory -Path $zipParent -Force | Out-Null
    }
} else {
    $targetDir = $OutputDir
    if (-not $targetDir) {
        $desktop = Join-Path $env:USERPROFILE "Desktop"
        if ($env:USERPROFILE -and (Test-Path -LiteralPath $desktop)) {
            $targetDir = $desktop
        } else {
            $targetDir = "C:\AsiWin\Diagnostics"
        }
    }
    if (-not (Test-Path -LiteralPath $targetDir)) {
        New-Item -ItemType Directory -Path $targetDir -Force | Out-Null
    }
    $zipPath = Join-Path $targetDir "asiwin-diag-report-$utcStamp.zip"
}

$anonMap = Build-AnonymizeMap -AnonEnabled $isAnon
$stageRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("asiwin-diag-" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $stageRoot -Force | Out-Null

$espInfo = $null
$collectionWarnings = New-Object System.Collections.Generic.List[string]

try {
    # -----------------------------------------------------------------------
    # 1. ESP Crash-Only Blackbox & Boot Metadata
    # -----------------------------------------------------------------------
    Write-DiagStep "Collecting ESP blackbox & boot configuration (\EFI\ASIWIN\*)..."
    $espDir = Join-Path $stageRoot "esp"
    New-Item -ItemType Directory -Path $espDir -Force | Out-Null
    $espSummary = [ordered]@{
        mounted_source = "none"
        last_crash_bin = @{ present = $false }
        boot_cfg       = @{ present = $false }
        boot_slots     = @{ present = $false }
    }

    $espInfo = Mount-WinEspSafe -OverrideDrive $EspDrive
    $espSummary.mounted_source = $espInfo.Source
    if ($espInfo.DriveLetter) {
        $espRoot = "$($espInfo.DriveLetter):\EFI\ASIWIN"
        $crashBinSrc = Join-Path $espRoot "last_crash.bin"
        if (Test-Path -LiteralPath $crashBinSrc) {
            $crashDst = Join-Path $espDir "last_crash.bin"
            Copy-Item -LiteralPath $crashBinSrc -Destination $crashDst -Force
            $fi = Get-Item -LiteralPath $crashDst
            $sha = (Get-FileHash -LiteralPath $crashDst -Algorithm SHA256).Hash.ToLowerInvariant()
            $magicHex = ""
            try {
                $hdrBytes = [System.IO.File]::ReadAllBytes($crashDst)
                $take = [Math]::Min(16, $hdrBytes.Length)
                if ($take -gt 0) {
                    $magicHex = (($hdrBytes[0..($take - 1)] | ForEach-Object { $_.ToString("x2") }) -join "")
                }
            } catch {}
            $espSummary.last_crash_bin = @{
                present        = $true
                size_bytes     = $fi.Length
                last_write_utc = $fi.LastWriteTimeUtc.ToString("o")
                sha256         = $sha
                header_hex_16b = $magicHex
            }
        }

        $bootCfgSrc = Join-Path $espRoot "boot.cfg"
        if (Test-Path -LiteralPath $bootCfgSrc) {
            $rawCfg = Get-Content -LiteralPath $bootCfgSrc -Raw -ErrorAction SilentlyContinue
            Write-SanitizedTextFile -Path (Join-Path $espDir "boot.cfg") -Content ([string]$rawCfg) -AnonMap $anonMap -AnonEnabled $isAnon
            $espSummary.boot_cfg = @{ present = $true }
        }

        $slotsSrc = Join-Path $espRoot "boot_slots.json"
        if (Test-Path -LiteralPath $slotsSrc) {
            $rawSlots = Get-Content -LiteralPath $slotsSrc -Raw -ErrorAction SilentlyContinue
            Write-SanitizedTextFile -Path (Join-Path $espDir "boot_slots.json") -Content ([string]$rawSlots) -AnonMap $anonMap -AnonEnabled $isAnon
            $espSummary.boot_slots = @{ present = $true }
        }
    } else {
        $collectionWarnings.Add("WINESP / EFI System Partition could not be mounted (elevation may be required).")
    }
    Write-SanitizedJsonFile -Path (Join-Path $espDir "esp_summary.json") -Object $espSummary -AnonMap $anonMap -AnonEnabled $isAnon

    # -----------------------------------------------------------------------
    # 2. Runtime Health Report, BootGuard Log & Registry Metadata
    # -----------------------------------------------------------------------
    Write-DiagStep "Collecting C:\AsiWin\health_report.json, AsiWinBootGuard.log & BootGuard metadata..."
    $runtimeDir = Join-Path $stageRoot "runtime"
    $logsDir = Join-Path $stageRoot "logs"
    New-Item -ItemType Directory -Path $runtimeDir -Force | Out-Null
    New-Item -ItemType Directory -Path $logsDir -Force | Out-Null

    $healthSrc = "C:\AsiWin\health_report.json"
    if (Test-Path -LiteralPath $healthSrc) {
        $rawHealth = Get-Content -LiteralPath $healthSrc -Raw -ErrorAction SilentlyContinue
        Write-SanitizedTextFile -Path (Join-Path $runtimeDir "health_report.json") -Content ([string]$rawHealth) -AnonMap $anonMap -AnonEnabled $isAnon
    }

    $bgLogSrc = Join-Path (if ($env:SystemRoot) { $env:SystemRoot } else { "C:\Windows" }) "Logs\AsiWinBootGuard.log"
    if (Test-Path -LiteralPath $bgLogSrc) {
        $rawBgLog = Get-Content -LiteralPath $bgLogSrc -Raw -ErrorAction SilentlyContinue
        Write-SanitizedTextFile -Path (Join-Path $logsDir "AsiWinBootGuard.log") -Content ([string]$rawBgLog) -AnonMap $anonMap -AnonEnabled $isAnon
    }

    $bgReg = Read-SafeRegistryKey -RegPath "HKLM:\SOFTWARE\AsiWin\BootGuard"
    Write-SanitizedJsonFile -Path (Join-Path $runtimeDir "bootguard_registry.json") -Object $bgReg -AnonMap $anonMap -AnonEnabled $isAnon

    # -----------------------------------------------------------------------
    # 3. Kernel Minidumps (up to 3 latest C:\Windows\Minidump\*.dmp)
    # -----------------------------------------------------------------------
    $minidumpDir = Join-Path $stageRoot "minidumps"
    New-Item -ItemType Directory -Path $minidumpDir -Force | Out-Null
    $minidumpIndex = @()
    $sysMinidumpRoot = Join-Path (if ($env:SystemRoot) { $env:SystemRoot } else { "C:\Windows" }) "Minidump"
    if (-not $SkipMinidumps -and $MaxMinidumps -gt 0 -and (Test-Path -LiteralPath $sysMinidumpRoot)) {
        Write-DiagStep "Collecting up to $MaxMinidumps latest kernel minidumps from $sysMinidumpRoot..."
        $dumps = @(
            Get-ChildItem -LiteralPath $sysMinidumpRoot -Filter "*.dmp" -File -ErrorAction SilentlyContinue |
                Sort-Object -Property LastWriteTimeUtc -Descending |
                Select-Object -First $MaxMinidumps
        )
        foreach ($d in $dumps) {
            $dst = Join-Path $minidumpDir $d.Name
            try {
                Copy-Item -LiteralPath $d.FullName -Destination $dst -Force
                $sha = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash.ToLowerInvariant()
                $minidumpIndex += [ordered]@{
                    file_name      = $d.Name
                    size_bytes     = $d.Length
                    last_write_utc = $d.LastWriteTimeUtc.ToString("o")
                    sha256         = $sha
                }
            } catch {
                $collectionWarnings.Add("Could not copy minidump $($d.Name): $($_.Exception.Message)")
            }
        }
    }
    Write-SanitizedJsonFile -Path (Join-Path $minidumpDir "minidump_index.json") -Object $minidumpIndex -AnonMap $anonMap -AnonEnabled $isAnon

    # -----------------------------------------------------------------------
    # 4. PnP Device Status (Apple*, APPL*, APG*, MSFT0101, Broadcom)
    # -----------------------------------------------------------------------
    Write-DiagStep "Collecting PnP device status (Apple*, MSFT0101)..."
    $pnpDir = Join-Path $stageRoot "pnp"
    New-Item -ItemType Directory -Path $pnpDir -Force | Out-Null
    $pnpRecords = @()
    $pnpMatchRegex = '(?i)(^Apple|ACPI\\APPL|ACPI\\APG|ACPI\\APA|ACPI\\APP|ACPI\\APC|ACPI\\APM|ACPI\\APN|ACPI\\NTAS0024|ACPI\\AURA|ACPI\\MSFT0101|ACPI\\BCM43|PCI\\VEN_14E4)'
    try {
        $allDevs = @(Get-PnpDevice -ErrorAction Stop)
        $filtered = @($allDevs | Where-Object {
            ($_.FriendlyName -and $_.FriendlyName -match '(?i)Apple|TPM|Trusted Platform|Broadcom') -or
            ($_.InstanceId -and $_.InstanceId -match $pnpMatchRegex)
        })
        foreach ($dev in $filtered) {
            $drvVer = ""
            $drvInf = ""
            try {
                $pVer = Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName "DEVPKEY_Device_DriverVersion" -ErrorAction SilentlyContinue
                if ($pVer) { $drvVer = [string]$pVer.Data }
                $pInf = Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName "DEVPKEY_Device_DriverInfPath" -ErrorAction SilentlyContinue
                if ($pInf) { $drvInf = [string]$pInf.Data }
            } catch {}
            $instId = [string]$dev.InstanceId
            if ($isAnon -and $instId -match '^USB\\') {
                # Redact USB serial-number instance tail when anonymized
                $parts = $instId -split '\\'
                if ($parts.Length -ge 3) {
                    $instId = "$($parts[0])\$($parts[1])\<REDACTED_USB_SERIAL>"
                }
            }
            $pnpRecords += [ordered]@{
                status        = [string]$dev.Status
                class         = [string]$dev.Class
                friendly_name = [string]$dev.FriendlyName
                instance_id   = $instId
                problem       = [string]$dev.Problem
                driver_ver    = $drvVer
                driver_inf    = $drvInf
            }
        }
    } catch {
        $collectionWarnings.Add("Get-PnpDevice failed: $($_.Exception.Message)")
    }
    Write-SanitizedJsonFile -Path (Join-Path $pnpDir "apple_pnp_devices.json") -Object $pnpRecords -AnonMap $anonMap -AnonEnabled $isAnon
    $pnpTable = ($pnpRecords | ForEach-Object {
        "{0,-8} {1,-18} {2,-14} {3,-38} {4}" -f $_.status, $_.class, $_.driver_ver, $_.friendly_name, $_.instance_id
    }) -join [Environment]::NewLine
    Write-SanitizedTextFile -Path (Join-Path $pnpDir "apple_pnp_devices.txt") -Content $pnpTable -AnonMap $anonMap -AnonEnabled $isAnon

    # -----------------------------------------------------------------------
    # 5. WDDM / AGX Refusal & TDR Counters from Registry + Display Events
    # -----------------------------------------------------------------------
    Write-DiagStep "Collecting WDDM / AGX refusal & TDR counters from registry..."
    $gpuDir = Join-Path $stageRoot "wddm_agx"
    New-Item -ItemType Directory -Path $gpuDir -Force | Out-Null

    $gpuCounters = [ordered]@{
        graphics_drivers = Read-SafeRegistryKey -RegPath "HKLM:\SYSTEM\CurrentControlSet\Control\GraphicsDrivers"
        graphics_sched   = Read-SafeRegistryKey -RegPath "HKLM:\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Scheduler"
        services         = [ordered]@{}
        display_classes  = @()
    }
    foreach ($svcName in @("AppleAgx", "AppleAgxWddm", "AppleDisplay")) {
        $svcBase = "HKLM:\SYSTEM\CurrentControlSet\Services\$svcName"
        if (Test-Path -LiteralPath $svcBase) {
            $gpuCounters.services[$svcName] = [ordered]@{
                root       = Read-SafeRegistryKey -RegPath $svcBase
                parameters = Read-SafeRegistryKey -RegPath "$svcBase\Parameters"
                diag       = Read-SafeRegistryKey -RegPath "$svcBase\Diagnostics"
                tdr        = Read-SafeRegistryKey -RegPath "$svcBase\Tdr"
            }
        }
    }

    $dispClassRoot = "HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
    if (Test-Path -LiteralPath $dispClassRoot) {
        $subKeys = @(Get-ChildItem -LiteralPath $dispClassRoot -ErrorAction SilentlyContinue)
        foreach ($sk in $subKeys) {
            $skName = $sk.PSChildName
            $skPath = $sk.PSPath
            if ($sk -is [System.IDisposable]) { $sk.Dispose() }
            if ($skName -notmatch '^\d{4}$') { continue }
            $props = Read-SafeRegistryKey -RegPath $skPath
            if ($props) {
                $gpuCounters.display_classes += [ordered]@{
                    subkey     = $skName
                    properties = $props
                    mem_mgr    = Read-SafeRegistryKey -RegPath "$dispClassRoot\$skName\MemoryManager"
                }
            }
        }
    }
    Write-SanitizedJsonFile -Path (Join-Path $gpuDir "wddm_agx_counters.json") -Object $gpuCounters -AnonMap $anonMap -AnonEnabled $isAnon

    $tdrEvents = @()
    try {
        $rawEvts = @(Get-WinEvent -FilterHashtable @{ LogName = "System"; Id = @(4101, 4109, 41, 1001, 6008) } -MaxEvents 50 -ErrorAction SilentlyContinue)
        foreach ($ev in $rawEvts) {
            $tdrEvents += [ordered]@{
                time_utc      = $ev.TimeCreated.ToUniversalTime().ToString("o")
                id            = $ev.Id
                level         = [string]$ev.LevelDisplayName
                provider_name = [string]$ev.ProviderName
                message       = ([string]$ev.Message)
            }
        }
    } catch {
        $collectionWarnings.Add("System TDR/BugCheck event query warning: $($_.Exception.Message)")
    }
    Write-SanitizedJsonFile -Path (Join-Path $gpuDir "display_tdr_events.json") -Object $tdrEvents -AnonMap $anonMap -AnonEnabled $isAnon

    # -----------------------------------------------------------------------
    # 6. BCD Summary (bcdedit /enum all + locale-independent 250000f0/f4)
    # -----------------------------------------------------------------------
    Write-DiagStep "Collecting BCD summary..."
    $bcdDir = Join-Path $stageRoot "bcd"
    New-Item -ItemType Directory -Path $bcdDir -Force | Out-Null

    $bcdText = ""
    try {
        $bcdRaw = & bcdedit.exe /enum all 2>&1
        $bcdText = (@($bcdRaw) | ForEach-Object { $_.ToString() }) -join [Environment]::NewLine
    } catch {
        $bcdText = "bcdedit failed: $($_.Exception.Message)"
        $collectionWarnings.Add($bcdText)
    }
    Write-SanitizedTextFile -Path (Join-Path $bcdDir "bcd_summary.txt") -Content $bcdText -AnonMap $anonMap -AnonEnabled $isAnon

    $bcdElements = @()
    $bcdObjRoot = "HKLM:\BCD00000000\Objects"
    if (Test-Path -LiteralPath $bcdObjRoot) {
        $objKeys = @(Get-ChildItem -LiteralPath $bcdObjRoot -ErrorAction SilentlyContinue)
        foreach ($ok in $objKeys) {
            $guid = $ok.PSChildName
            if ($ok -is [System.IDisposable]) { $ok.Dispose() }
            if ($guid -notmatch '^\{[0-9A-Fa-f-]{36}\}$') { continue }
            $desc = (Get-ItemProperty -LiteralPath "$bcdObjRoot\$guid\Elements\12000004" -Name "Element" -ErrorAction SilentlyContinue).Element
            $hypRaw = (Get-ItemProperty -LiteralPath "$bcdObjRoot\$guid\Elements\250000f0" -Name "Element" -ErrorAction SilentlyContinue).Element
            $vsmRaw = (Get-ItemProperty -LiteralPath "$bcdObjRoot\$guid\Elements\250000f4" -Name "Element" -ErrorAction SilentlyContinue).Element
            if ($desc -or $hypRaw -or $vsmRaw) {
                $hypVal = if ($hypRaw -is [byte[]] -and $hypRaw.Length -gt 0) { [int]$hypRaw[0] } else { $null }
                $vsmVal = if ($vsmRaw -is [byte[]] -and $vsmRaw.Length -gt 0) { [int]$vsmRaw[0] } else { $null }
                $bcdElements += [ordered]@{
                    guid                    = $guid
                    description             = [string]$desc
                    hypervisor_launch_250f0 = $hypVal
                    vsm_launch_250f4        = $vsmVal
                }
            }
        }
    }
    Write-SanitizedJsonFile -Path (Join-Path $bcdDir "bcd_elements.json") -Object $bcdElements -AnonMap $anonMap -AnonEnabled $isAnon

    # -----------------------------------------------------------------------
    # 7. TPM / BitLocker / Secure Boot / DeviceGuard Status (NO RECOVERY KEYS!)
    # -----------------------------------------------------------------------
    Write-DiagStep "Collecting Secure Boot, TPM, BitLocker status (NO keys) & DeviceGuard..."
    $secDir = Join-Path $stageRoot "security"
    New-Item -ItemType Directory -Path $secDir -Force | Out-Null

    $sbState = "unknown"
    try {
        $sbState = [string](Confirm-SecureBootUEFI -ErrorAction Stop)
    } catch {
        $sbState = "unavailable: $($_.Exception.Message)"
    }

    $tpmSummary = [ordered]@{ available = $false }
    try {
        $t = Get-Tpm -ErrorAction Stop
        $tpmSummary = [ordered]@{
            available            = $true
            tpm_present          = [bool]$t.TpmPresent
            tpm_ready            = [bool]$t.TpmReady
            tpm_enabled          = [bool]$t.TpmEnabled
            tpm_activated        = [bool]$t.TpmActivated
            tpm_owned            = [bool]$t.TpmOwned
            manufacturer_id_txt  = [string]$t.ManufacturerIdTxt
            manufacturer_version = [string]$t.ManufacturerVersion
            managed_auth_level   = [string]$t.ManagedAuthLevel
        }
    } catch {
        $tpmSummary.error = $_.Exception.Message
    }

    # STRICT PRIVACY: ONLY `manage-bde -status` (NEVER `-protectors -get`!)
    $bdeStatusText = ""
    try {
        $bdeRaw = & manage-bde.exe -status 2>&1
        $bdeStatusText = (@($bdeRaw) | ForEach-Object { $_.ToString() }) -join [Environment]::NewLine
    } catch {
        $bdeStatusText = "manage-bde -status unavailable: $($_.Exception.Message)"
    }
    Write-SanitizedTextFile -Path (Join-Path $secDir "manage_bde_status.txt") -Content $bdeStatusText -AnonMap $anonMap -AnonEnabled $isAnon

    $dgCim = $null
    try {
        $dgObj = Get-CimInstance -ClassName "Win32_DeviceGuard" -Namespace "root\Microsoft\Windows\DeviceGuard" -ErrorAction SilentlyContinue
        if ($dgObj) {
            $dgCim = [ordered]@{
                vbs_status                  = $dgObj.VirtualizationBasedSecurityStatus
                security_services_configured = @($dgObj.SecurityServicesConfigured)
                security_services_running    = @($dgObj.SecurityServicesRunning)
                code_integrity_policy_state  = $dgObj.CodeIntegrityPolicyEnforcementStatus
            }
        }
    } catch {}

    $secStatus = [ordered]@{
        secure_boot_uefi          = $sbState
        tpm                       = $tpmSummary
        bitlocker_policy          = Read-SafeRegistryKey -RegPath "HKLM:\SYSTEM\CurrentControlSet\Control\BitLocker"
        device_guard_registry     = Read-SafeRegistryKey -RegPath "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard"
        hvci_registry             = Read-SafeRegistryKey -RegPath "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity"
        device_guard_live         = $dgCim
        bitlocker_recovery_keys   = "NEVER_COLLECTED_BY_POLICY"
    }
    Write-SanitizedJsonFile -Path (Join-Path $secDir "security_status.json") -Object $secStatus -AnonMap $anonMap -AnonEnabled $isAnon

    # -----------------------------------------------------------------------
    # 8. System Summary, Privacy README & Manifest
    # -----------------------------------------------------------------------
    $osInfo = [ordered]@{}
    try {
        $os = Get-CimInstance -ClassName "Win32_OperatingSystem" -ErrorAction SilentlyContinue
        $cs = Get-CimInstance -ClassName "Win32_ComputerSystem" -ErrorAction SilentlyContinue
        if ($os) {
            $osInfo.caption = [string]$os.Caption
            $osInfo.version = [string]$os.Version
            $osInfo.build_number = [string]$os.BuildNumber
            $osInfo.os_architecture = [string]$os.OSArchitecture
            $osInfo.last_boot_utc = $os.LastBootUpTime.ToUniversalTime().ToString("o")
        }
        if ($cs) {
            $osInfo.manufacturer = [string]$cs.Manufacturer
            $osInfo.model = [string]$cs.Model
            $osInfo.total_physical_memory_bytes = [int64]$cs.TotalPhysicalMemory
            $osInfo.hypervisor_present = [bool]$cs.HypervisorPresent
        }
    } catch {}

    $readmeText = @"
AsiWin Crash-Only Diagnostic Archive
Generated UTC : $utcStamp
Anonymized    : $isAnon
Collector Ver : $($script:CollectorVersion)

Privacy & Secret Filtering Summary:
  - Allowlist-only collection (no user documents, credentials, SAM/SECURITY hives, or BitLocker recovery keys).
  - Secret / BitLocker key scrubber ran across all text & JSON outputs.
  - Redactions applied: $($script:RedactionsApplied)
  - Blocked sensitive registry property names: $($script:BlockedKeyMatches)
"@
    Set-Content -LiteralPath (Join-Path $stageRoot "README_PRIVACY.txt") -Value $readmeText -Encoding UTF8

    $fileEntries = @()
    $allFiles = @(Get-ChildItem -LiteralPath $stageRoot -Recurse -File | Sort-Object -Property FullName)
    foreach ($f in $allFiles) {
        $rel = $f.FullName.Substring($stageRoot.Length).TrimStart('\', '/')
        $sha = (Get-FileHash -LiteralPath $f.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
        $fileEntries += [ordered]@{
            path       = $rel.Replace('\', '/')
            size_bytes = $f.Length
            sha256     = $sha
        }
    }

    $manifest = [ordered]@{
        schema_version        = 1
        collector_version     = $script:CollectorVersion
        generated_utc         = (Get-Date).ToUniversalTime().ToString("o")
        anonymized            = $isAnon
        elevated_admin        = $isAdmin
        redactions_applied    = $script:RedactionsApplied
        blocked_secret_keys   = $script:BlockedKeyMatches
        excluded_by_policy    = @(
            "SAM_and_SECURITY_hives",
            "BitLocker_recovery_keys",
            "Credentials_and_LSASS",
            "User_documents_and_profiles",
            "Raw_hardware_serials_when_anonymized"
        )
        system                = $osInfo
        warnings              = @($collectionWarnings)
        files                 = $fileEntries
    }
    Write-SanitizedJsonFile -Path (Join-Path $stageRoot "manifest.json") -Object $manifest -AnonMap $anonMap -AnonEnabled $isAnon

    # -----------------------------------------------------------------------
    # 9. Package into ZIP archive
    # -----------------------------------------------------------------------
    Write-DiagStep "Compressing diagnostic archive -> $zipPath"
    if (Test-Path -LiteralPath $zipPath) {
        Remove-Item -LiteralPath $zipPath -Force
    }
    Compress-Archive -Path (Join-Path $stageRoot "*") -DestinationPath $zipPath -CompressionLevel Optimal -Force

    $zipFi = Get-Item -LiteralPath $zipPath
    $zipSha = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
    Write-Host ""
    Write-DiagStep "Diagnostic bundle created successfully:"
    Write-Host "  Archive     : $($zipFi.FullName)" -ForegroundColor Green
    Write-Host "  Size        : $($zipFi.Length) bytes" -ForegroundColor Green
    Write-Host "  SHA-256     : $zipSha" -ForegroundColor Green
    Write-Host "  Anonymized  : $isAnon (redactions=$($script:RedactionsApplied), blocked_keys=$($script:BlockedKeyMatches))" -ForegroundColor Green
} finally {
    Dismount-WinEspSafe -EspInfo $espInfo
    if (Test-Path -LiteralPath $stageRoot) {
        Remove-Item -LiteralPath $stageRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}

exit 0
