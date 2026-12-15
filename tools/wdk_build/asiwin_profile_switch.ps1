<#
.SYNOPSIS
    AsiWin Post-Install Boot Profile Switcher & Status CLI (GamingThinEL2 <-> SecurityDevNV2).

.DESCRIPTION
    Safely inspects or switches the active AsiWin EL2 boot profile on a running
    Native Windows 11 ARM64 installation on Apple Silicon:

      - GamingThinEL2 (slug: gaming_wx, default):
          * WINESP:\EFI\ASIWIN\boot.cfg -> profile=gaming_wx, el2_wx=1, feat_nv2=0, win_flags=0x0000000793cf13bf
          * BCD: hypervisorlaunchtype=off, vsmlaunchtype=off
          * AsiWinBootGuard: BootProfile=GamingThinEL2, EnforceHypervisorOff=1, VBS/HVCI=0

      - SecurityDevNV2 (slug: security_nv2):
          * WINESP:\EFI\ASIWIN\boot.cfg -> profile=security_nv2, el2_wx=1, feat_nv2=1, win_flags=0x00000007f3cf13bf
          * BCD: hypervisorlaunchtype=auto, vsmlaunchtype=auto (ONLY with -WhqlSigned;
            otherwise vsmlaunchtype=off to prevent 0x7B BSOD on test-signed AppleAns.sys)
          * Guarantees {asiwin-thin-el2} rescue BCD entry exists with hypervisorlaunchtype=off
          * AsiWinBootGuard: BootProfile=SecurityDevNV2, EnforceHypervisorOff=0

    Safety guarantees:
      - Safely mounts WINESP (never touches macOS APFS or Recovery) and releases temporary
        drive letters in a finally block.
      - Updates WINESP:\EFI\ASIWIN\boot.cfg atomically (.tmp -> verify -> rename).
      - Checks BitLocker protection status on C:; if Protection is On with PCR 0/4 active,
        suspends BitLocker for 1 reboot (`manage-bde -protectors -disable C: -RebootCount 1`)
        so switching EL2 win_flags never triggers an unexpected BitLocker Recovery screen.
      - Supports -DryRun to preview every planned change without mutating disk, BCD, or registry.

.EXAMPLE
    # Query current boot profile, boot.cfg, BCD, BootGuard, and BitLocker status
    powershell.exe -ExecutionPolicy Bypass -File .\asiwin_profile_switch.ps1 -Status

.EXAMPLE
    # Preview switching to SecurityDevNV2 without making any changes
    powershell.exe -ExecutionPolicy Bypass -File .\asiwin_profile_switch.ps1 -TargetProfile SecurityDevNV2 -DryRun

.EXAMPLE
    # Switch to SecurityDevNV2 with WHQL-signed drivers (enables vsmlaunchtype=auto / VBS / HVCI)
    powershell.exe -ExecutionPolicy Bypass -File .\asiwin_profile_switch.ps1 -TargetProfile SecurityDevNV2 -WhqlSigned

.EXAMPLE
    # Switch back to GamingThinEL2 for maximum native gaming FPS
    powershell.exe -ExecutionPolicy Bypass -File .\asiwin_profile_switch.ps1 -TargetProfile GamingThinEL2
#>
[CmdletBinding(DefaultParameterSetName = "Status")]
param(
    [Parameter(Mandatory = $false, ParameterSetName = "Status")]
    [switch]$Status,

    [Parameter(Mandatory = $true, ParameterSetName = "Switch")]
    [ValidateSet("GamingThinEL2", "SecurityDevNV2")]
    [string]$TargetProfile,

    [Parameter(Mandatory = $false, ParameterSetName = "Switch")]
    [switch]$WhqlSigned,

    [Parameter(Mandatory = $false, ParameterSetName = "Switch")]
    [switch]$DryRun,

    [Parameter(Mandatory = $false, ParameterSetName = "Switch")]
    [switch]$NoRebootPrompt,

    [Parameter(Mandatory = $false)]
    [string]$EspDrive = "",

    [Parameter(Mandatory = $false)]
    [string]$BootGuardInstallerPath = "",

    [Parameter(Mandatory = $false, ParameterSetName = "Status")]
    [switch]$Json
)

$ErrorActionPreference = "Stop"

$script:RescueTag = "{asiwin-thin-el2}"
$script:RescueDescription = "Windows 11 ARM64 (AsiWin Thin-EL2 Rescue {asiwin-thin-el2})"
$script:LogPath = Join-Path (if ($env:SystemRoot) { $env:SystemRoot } else { "C:\Windows" }) "Logs\AsiWinBootGuard.log"

function Get-ProfileSpec([string]$ProfileName, [bool]$IsWhqlSigned) {
    if ($ProfileName -eq "SecurityDevNV2") {
        $vsm = if ($IsWhqlSigned) { "auto" } else { "off" }
        return [ordered]@{
            BootProfile          = "SecurityDevNV2"
            ProfileSlug          = "security_nv2"
            El2Wx                = 1
            FeatNv2              = 1
            WinFlags             = "0x00000007f3cf13bf"
            HypervisorLaunchType = "auto"
            VsmLaunchType        = $vsm
            EnforceHypervisorOff = 0
        }
    }
    return [ordered]@{
        BootProfile          = "GamingThinEL2"
        ProfileSlug          = "gaming_wx"
        El2Wx                = 1
        FeatNv2              = 0
        WinFlags             = "0x0000000793cf13bf"
        HypervisorLaunchType = "off"
        VsmLaunchType        = "off"
        EnforceHypervisorOff = 1
    }
}

function Write-SwitchStep([string]$Message) {
    Write-Host "[AsiWin-Profile] $Message" -ForegroundColor Cyan
}

function Write-SwitchWarn([string]$Message) {
    Write-Host "[AsiWin-Profile] WARN: $Message" -ForegroundColor Yellow
}

function Write-SwitchLog([string]$Line) {
    if ($DryRun) { return }
    try {
        $dir = Split-Path -Parent $script:LogPath
        if ($dir -and -not (Test-Path -LiteralPath $dir)) {
            New-Item -ItemType Directory -Path $dir -Force | Out-Null
        }
        $stamp = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
        Add-Content -Path $script:LogPath -Value "[$stamp] [ProfileSwitch] $Line" -Encoding UTF8
    } catch {}
}

function Invoke-SwitchCmd([string]$Exe, [string[]]$Arguments, [switch]$IgnoreExitCode, [switch]$CaptureOutput) {
    $cmdText = "$Exe $($Arguments -join ' ')"
    if ($DryRun) {
        Write-Host "  [DryRun] $cmdText" -ForegroundColor DarkGray
        if ($CaptureOutput) {
            return @{ ExitCode = 0; Output = "" }
        }
        return 0
    }
    Write-Host "  > $cmdText" -ForegroundColor DarkGray
    $raw = & $Exe @Arguments 2>&1
    $rc = $LASTEXITCODE
    $text = (@($raw) | ForEach-Object { $_.ToString() }) -join [Environment]::NewLine
    Write-SwitchLog "CMD rc=${rc}: $cmdText"
    if (-not $IgnoreExitCode -and $rc -ne 0) {
        throw "Command failed (rc=${rc}): $cmdText`n$text"
    }
    if ($CaptureOutput) {
        return @{ ExitCode = $rc; Output = $text }
    }
    return $rc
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
        throw "Specified -EspDrive '${OverrideDrive}' does not exist or is not accessible."
    }

    # 1. Prefer volume explicitly labeled WINESP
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
                if (-not $free) { throw "No free drive letters available to mount WINESP." }
                Add-PartitionAccessPath -DiskNumber $part.DiskNumber -PartitionNumber $part.PartitionNumber -AccessPath "${free}:\" -ErrorAction Stop
                $info.DriveLetter = $free
                $info.MountedByUs = $true
                $info.Partition = $part
                $info.Source = "winesp-temp-mount"
                return $info
            }
        }
    } catch {
        Write-SwitchWarn "WINESP label lookup warning: $($_.Exception.Message)"
    }

    # 2. Fallback: find EFI System Partition containing \EFI\ASIWIN or \EFI\Microsoft\Boot\BCD
    #    STRICT SAFETY: ONLY GPT EFI System Partition GUID; never Apple APFS (7C3457EF-...)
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
        Write-SwitchWarn "EFI System Partition probe warning: $($_.Exception.Message)"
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
        Write-SwitchWarn "Could not dismount temporary WINESP drive $($EspInfo.DriveLetter):: $($_.Exception.Message)"
    }
}

function Parse-BootCfg([string]$Path) {
    $kv = [ordered]@{}
    if (-not $Path -or -not (Test-Path -LiteralPath $Path)) {
        return $kv
    }
    $lines = Get-Content -LiteralPath $Path -ErrorAction SilentlyContinue
    foreach ($line in $lines) {
        $trim = $line.Trim()
        if (-not $trim -or $trim.StartsWith("#") -or $trim.StartsWith(";")) { continue }
        $idx = $trim.IndexOf("=")
        if ($idx -gt 0) {
            $k = $trim.Substring(0, $idx).Trim().ToLowerInvariant()
            $v = $trim.Substring($idx + 1).Trim()
            $kv[$k] = $v
        }
    }
    return $kv
}

function Render-BootCfgContent([string]$ExistingPath, [System.Collections.Specialized.OrderedDictionary]$Spec) {
    $managedKeys = @("profile", "boot_profile", "el2_wx", "feat_nv2", "win_flags", "updated_utc")
    $preservedLines = New-Object System.Collections.Generic.List[string]

    if ($ExistingPath -and (Test-Path -LiteralPath $ExistingPath)) {
        $oldLines = @(Get-Content -LiteralPath $ExistingPath -ErrorAction SilentlyContinue)
        foreach ($line in $oldLines) {
            $trim = $line.Trim()
            if (-not $trim) { continue }
            if ($trim.StartsWith("# AsiWin EL2 Boot Configuration")) { continue }
            $idx = $trim.IndexOf("=")
            if (-not $trim.StartsWith("#") -and -not $trim.StartsWith(";") -and $idx -gt 0) {
                $k = $trim.Substring(0, $idx).Trim().ToLowerInvariant()
                if ($k -in $managedKeys) { continue }
            }
            $preservedLines.Add($line)
        }
    }

    $outLines = New-Object System.Collections.Generic.List[string]
    $outLines.Add("# AsiWin EL2 Boot Configuration (managed atomically by asiwin_profile_switch.ps1)")
    $outLines.Add("profile=$($Spec.ProfileSlug)")
    $outLines.Add("boot_profile=$($Spec.BootProfile)")
    $outLines.Add("el2_wx=$($Spec.El2Wx)")
    $outLines.Add("feat_nv2=$($Spec.FeatNv2)")
    $outLines.Add("win_flags=$($Spec.WinFlags)")
    $outLines.Add("updated_utc=$((Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ'))")
    foreach ($pl in $preservedLines) {
        $outLines.Add($pl)
    }
    return ($outLines -join "`n") + "`n"
}

function Write-BootCfgAtomic([string]$EspDriveLetter, [System.Collections.Specialized.OrderedDictionary]$Spec) {
    $asiDir = "${EspDriveLetter}:\EFI\ASIWIN"
    $cfgPath = Join-Path $asiDir "boot.cfg"
    $tmpPath = Join-Path $asiDir "boot.cfg.tmp"
    $prevPath = Join-Path $asiDir "boot.cfg.prev"

    $newContent = Render-BootCfgContent -ExistingPath $cfgPath -Spec $Spec

    if ($DryRun) {
        Write-SwitchStep "[DryRun] Would atomically update $cfgPath (.tmp -> rename):"
        foreach ($ln in ($newContent -split "`n")) {
            if ($ln) { Write-Host "    $ln" -ForegroundColor DarkGray }
        }
        return
    }

    if (-not (Test-Path -LiteralPath $asiDir)) {
        New-Item -ItemType Directory -Path $asiDir -Force | Out-Null
    }

    # Write UTF-8 (no BOM) with LF line endings to .tmp first
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($tmpPath, $newContent, $utf8NoBom)

    # Verify .tmp parses back with exact canonical values before atomic rename
    $check = Parse-BootCfg -Path $tmpPath
    if ($check["profile"] -ne $Spec.ProfileSlug -or
        $check["el2_wx"] -ne ([string]$Spec.El2Wx) -or
        $check["feat_nv2"] -ne ([string]$Spec.FeatNv2) -or
        $check["win_flags"] -ne $Spec.WinFlags) {
        Remove-Item -LiteralPath $tmpPath -Force -ErrorAction SilentlyContinue
        throw "Atomic verification failed on $tmpPath -- aborting before replacing $cfgPath!"
    }

    if (Test-Path -LiteralPath $cfgPath) {
        Copy-Item -LiteralPath $cfgPath -Destination $prevPath -Force
    }
    Move-Item -LiteralPath $tmpPath -Destination $cfgPath -Force

    # Post-rename verification
    $finalCheck = Parse-BootCfg -Path $cfgPath
    if ($finalCheck["win_flags"] -ne $Spec.WinFlags -or $finalCheck["profile"] -ne $Spec.ProfileSlug) {
        throw "Post-rename verification failed on $cfgPath!"
    }
    Write-SwitchStep "Updated $cfgPath atomically: profile=$($Spec.ProfileSlug), el2_wx=$($Spec.El2Wx), feat_nv2=$($Spec.FeatNv2), win_flags=$($Spec.WinFlags)"
    Write-SwitchLog "Atomic boot.cfg updated: profile=$($Spec.ProfileSlug) el2_wx=$($Spec.El2Wx) feat_nv2=$($Spec.FeatNv2) win_flags=$($Spec.WinFlags)"
}

function Find-ThinEl2RescueBcdGuid {
    try {
        $stored = (Get-ItemProperty -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -Name "RescueBcdGuid" -ErrorAction SilentlyContinue).RescueBcdGuid
        if ($stored -and $stored -match '^\{[0-9A-Fa-f-]{36}\}$' -and (Test-Path -LiteralPath "HKLM:\BCD00000000\Objects\$stored")) {
            return $stored
        }
        $bcdRoot = "HKLM:\BCD00000000\Objects"
        if (Test-Path -LiteralPath $bcdRoot) {
            $objKeys = @(Get-ChildItem -LiteralPath $bcdRoot -ErrorAction SilentlyContinue)
            foreach ($ok in $objKeys) {
                $guid = $ok.PSChildName
                if ($ok -is [System.IDisposable]) { $ok.Dispose() }
                if ($guid -notmatch '^\{[0-9A-Fa-f-]{36}\}$') { continue }
                $descPath = "$bcdRoot\$guid\Elements\12000004"
                if (Test-Path -LiteralPath $descPath) {
                    $desc = (Get-ItemProperty -LiteralPath $descPath -Name "Element" -ErrorAction SilentlyContinue).Element
                    if ($desc -and ($desc -like "*$($script:RescueTag)*" -or $desc -like "*AsiWin Thin-EL2 Rescue*")) {
                        return $guid
                    }
                }
            }
        }
    } catch {}
    return ""
}

function Ensure-RescueBcdEntry([bool]$IsWhqlSigned) {
    $rescueGuid = Find-ThinEl2RescueBcdGuid
    if (-not $rescueGuid) {
        Write-SwitchStep "Creating fallback rescue BCD entry $($script:RescueTag)..."
        if ($DryRun) {
            Write-Host "  [DryRun] bcdedit.exe /copy {current} /d `"$($script:RescueDescription)`"" -ForegroundColor DarkGray
            Write-Host "  [DryRun] bcdedit.exe /set <rescue-guid> hypervisorlaunchtype off" -ForegroundColor DarkGray
            Write-Host "  [DryRun] bcdedit.exe /set <rescue-guid> vsmlaunchtype off" -ForegroundColor DarkGray
            return "{dryrun-asiwin-thin-el2}"
        }
        $copyRes = Invoke-SwitchCmd "bcdedit.exe" @("/copy", "{current}", "/d", $script:RescueDescription) -CaptureOutput
        if ($copyRes.Output -match '(\{[0-9A-Fa-f-]{36}\})') {
            $rescueGuid = $Matches[1]
            Invoke-SwitchCmd "bcdedit.exe" @("/displayorder", $rescueGuid, "/addlast") -IgnoreExitCode | Out-Null
            Invoke-SwitchCmd "bcdedit.exe" @("/set", "{bootmgr}", "timeout", "5") -IgnoreExitCode | Out-Null
        } else {
            throw "Failed to parse GUID from bcdedit /copy output when creating $($script:RescueTag)."
        }
    } else {
        Write-SwitchStep "Verified existing $($script:RescueTag) rescue BCD entry: $rescueGuid"
    }

    Invoke-SwitchCmd "bcdedit.exe" @("/set", $rescueGuid, "hypervisorlaunchtype", "off") | Out-Null
    Invoke-SwitchCmd "bcdedit.exe" @("/set", $rescueGuid, "vsmlaunchtype", "off") -IgnoreExitCode | Out-Null
    if ($IsWhqlSigned) {
        Invoke-SwitchCmd "bcdedit.exe" @("/set", $rescueGuid, "testsigning", "off") -IgnoreExitCode | Out-Null
        Invoke-SwitchCmd "bcdedit.exe" @("/set", $rescueGuid, "nointegritychecks", "off") -IgnoreExitCode | Out-Null
    } else {
        Invoke-SwitchCmd "bcdedit.exe" @("/set", $rescueGuid, "testsigning", "on") -IgnoreExitCode | Out-Null
        Invoke-SwitchCmd "bcdedit.exe" @("/set", $rescueGuid, "nointegritychecks", "on") -IgnoreExitCode | Out-Null
    }

    if (-not $DryRun) {
        if (-not (Test-Path -LiteralPath "HKLM:\SOFTWARE\AsiWin\BootGuard")) {
            New-Item -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -Force | Out-Null
        }
        New-ItemProperty -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -Name "RescueBcdGuid" -Value $rescueGuid -PropertyType String -Force | Out-Null
        New-ItemProperty -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -Name "RescueBcdAlias" -Value $script:RescueTag -PropertyType String -Force | Out-Null
    }
    return $rescueGuid
}

function Get-BitLockerCStatus {
    $info = [ordered]@{
        protection_on      = $false
        tpm_protector      = $false
        pcr_0_or_4_active  = $false
        pcr_profile_raw    = ""
        prevent_encryption = $null
    }

    try {
        $pde = (Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Control\BitLocker" -Name "PreventDeviceEncryption" -ErrorAction SilentlyContinue).PreventDeviceEncryption
        if ($null -ne $pde) { $info.prevent_encryption = [int]$pde }
    } catch {}

    # 1. Check protection state via manage-bde -status C: (NEVER prints recovery keys)
    try {
        $raw = & manage-bde.exe -status C: 2>&1
        $txt = (@($raw) | ForEach-Object { $_.ToString() }) -join "`n"
        if ($txt -match '(?im)Protection Status:\s*(Protection On|On)') {
            $info.protection_on = $true
        }
        if ($txt -match '(?im)\bTPM\b') {
            $info.tpm_protector = $true
        }
    } catch {}

    # 2. Cross-check with Get-BitLockerVolume if available
    try {
        $blv = Get-BitLockerVolume -MountPoint "C:" -ErrorAction SilentlyContinue
        if ($blv) {
            if ([string]$blv.ProtectionStatus -eq "On") {
                $info.protection_on = $true
            }
            foreach ($kp in @($blv.KeyProtector)) {
                if ([string]$kp.KeyProtectorType -match '(?i)Tpm') {
                    $info.tpm_protector = $true
                }
            }
        }
    } catch {}

    # 3. If BitLocker protection is ON with TPM, inspect TPM PCR validation profile ONLY
    #    (-type TPM does NOT output recovery passwords; output is parsed strictly in-memory, never echoed!)
    if ($info.protection_on -and $info.tpm_protector) {
        $parsedPcrs = $false
        try {
            $tpmRaw = & manage-bde.exe -protectors -get C: -type TPM 2>&1
            $tpmLines = @($tpmRaw | ForEach-Object { $_.ToString() })
            $pcrNums = New-Object System.Collections.Generic.List[int]
            $inPcrBlock = $false
            foreach ($ln in $tpmLines) {
                if ($ln -match '(?i)PCR Validation Profile') {
                    $inPcrBlock = $true
                    continue
                }
                if ($inPcrBlock) {
                    if ($ln -match '^\s*(\d+(?:\s*,\s*\d+)*)\s*$') {
                        foreach ($tok in ($Matches[1] -split ',')) {
                            $n = 0
                            if ([int]::TryParse($tok.Trim(), [ref]$n)) {
                                $pcrNums.Add($n)
                            }
                        }
                        $parsedPcrs = $true
                    } elseif ($ln.Trim() -eq "") {
                        $inPcrBlock = $false
                    }
                }
            }
            if ($parsedPcrs -and $pcrNums.Count -gt 0) {
                $info.pcr_profile_raw = ($pcrNums | Sort-Object -Unique) -join ","
                if (($pcrNums -contains 0) -or ($pcrNums -contains 4)) {
                    $info.pcr_0_or_4_active = $true
                }
            }
        } catch {}

        # Conservative fail-safe: if TPM BitLocker is ON and PCR list could not be parsed, assume PCR 0/4 may be bound
        if (-not $parsedPcrs) {
            $info.pcr_0_or_4_active = $true
            $info.pcr_profile_raw = "indeterminate-tpm-active"
        }
    }

    return $info
}

function Resolve-HardenScriptPath([string]$ExplicitPath) {
    $candidates = @()
    if ($ExplicitPath) { $candidates += $ExplicitPath }
    if ($PSScriptRoot) { $candidates += (Join-Path $PSScriptRoot "harden_windows_update.ps1") }
    $candidates += "C:\AsiWin\harden_windows_update.ps1"
    foreach ($c in $candidates) {
        if ($c -and (Test-Path -LiteralPath $c)) {
            return $c
        }
    }
    return ""
}

function Read-CurrentBcdLaunchState {
    $state = [ordered]@{
        hypervisorlaunchtype = "unknown"
        vsmlaunchtype        = "unknown"
        testsigning          = "unknown"
        nointegritychecks    = "unknown"
        rescue_guid          = (Find-ThinEl2RescueBcdGuid)
    }
    try {
        $raw = & bcdedit.exe /enum "{current}" 2>&1
        $lines = @($raw | ForEach-Object { $_.ToString() })
        foreach ($ln in $lines) {
            if ($ln -match '^\s*hypervisorlaunchtype\s+(\S+)') { $state.hypervisorlaunchtype = $Matches[1].ToLowerInvariant() }
            elseif ($ln -match '^\s*vsmlaunchtype\s+(\S+)') { $state.vsmlaunchtype = $Matches[1].ToLowerInvariant() }
            elseif ($ln -match '^\s*testsigning\s+(\S+)') { $state.testsigning = $Matches[1].ToLowerInvariant() }
            elseif ($ln -match '^\s*nointegritychecks\s+(\S+)') { $state.nointegritychecks = $Matches[1].ToLowerInvariant() }
        }
    } catch {}
    return $state
}

# ===========================================================================
# Mode 1: -Status (Read-Only Inspection)
# ===========================================================================
if ($PSCmdlet.ParameterSetName -eq "Status") {
    $espInfo = $null
    try {
        $espInfo = Mount-WinEspSafe -OverrideDrive $EspDrive
        $bootCfgPath = if ($espInfo.DriveLetter) { "$($espInfo.DriveLetter):\EFI\ASIWIN\boot.cfg" } else { "" }
        $bootCfg = Parse-BootCfg -Path $bootCfgPath

        $bgReg = [ordered]@{}
        try {
            $p = Get-ItemProperty -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -ErrorAction SilentlyContinue
            if ($p) {
                $bgReg.BootProfile = [string]$p.BootProfile
                $bgReg.BootProfileSlug = [string]$p.BootProfileSlug
                $bgReg.WinFlags = [string]$p.WinFlags
                $bgReg.EnforceHypervisorOff = $p.EnforceHypervisorOff
                $bgReg.WhqlSigned = $p.WhqlSigned
                $bgReg.VaultVerified = $p.VaultVerified
                $bgReg.RescueBcdGuid = [string]$p.RescueBcdGuid
                $bgReg.HardenedUtc = [string]$p.HardenedUtc
            }
        } catch {}

        $bcdState = Read-CurrentBcdLaunchState
        $blStatus = Get-BitLockerCStatus

        $drift = @()
        if ($bootCfg.Count -gt 0 -and $bgReg.BootProfileSlug -and ($bootCfg["profile"] -ne $bgReg.BootProfileSlug)) {
            $drift += "boot.cfg profile ($($bootCfg['profile'])) != BootGuard registry ($($bgReg.BootProfileSlug))"
        }
        if ($bgReg.BootProfile -eq "GamingThinEL2" -and $bcdState.hypervisorlaunchtype -eq "auto") {
            $drift += "GamingThinEL2 expected hypervisorlaunchtype=off, found auto"
        }
        if ($bgReg.BootProfile -eq "SecurityDevNV2" -and $bcdState.hypervisorlaunchtype -eq "off") {
            $drift += "SecurityDevNV2 expected hypervisorlaunchtype=auto, found off"
        }

        $report = [ordered]@{
            esp_mount_source = $espInfo.Source
            boot_cfg_path    = $bootCfgPath
            boot_cfg         = $bootCfg
            boot_guard_reg   = $bgReg
            bcd_current      = $bcdState
            bitlocker_c      = $blStatus
            in_sync          = ($drift.Count -eq 0)
            drift_warnings   = $drift
        }

        if ($Json) {
            $report | ConvertTo-Json -Depth 6
        } else {
            Write-Host "=======================================================================" -ForegroundColor Cyan
            Write-Host " AsiWin Boot Profile Status" -ForegroundColor Cyan
            Write-Host "=======================================================================" -ForegroundColor Cyan
            Write-Host ("  ESP boot.cfg     : {0} (profile={1}, el2_wx={2}, feat_nv2={3}, win_flags={4})" -f `
                $(if ($bootCfgPath) { $bootCfgPath } else { "<unmounted>" }),
                $(if ($bootCfg["profile"]) { $bootCfg["profile"] } else { "<unset>" }),
                $(if ($bootCfg["el2_wx"]) { $bootCfg["el2_wx"] } else { "<unset>" }),
                $(if ($bootCfg["feat_nv2"]) { $bootCfg["feat_nv2"] } else { "<unset>" }),
                $(if ($bootCfg["win_flags"]) { $bootCfg["win_flags"] } else { "<unset>" }))
            Write-Host ("  BootGuard Reg    : BootProfile={0}, EnforceHypervisorOff={1}, WhqlSigned={2}" -f `
                $(if ($bgReg.BootProfile) { $bgReg.BootProfile } else { "<unset>" }),
                $(if ($null -ne $bgReg.EnforceHypervisorOff) { $bgReg.EnforceHypervisorOff } else { "<unset>" }),
                $(if ($null -ne $bgReg.WhqlSigned) { $bgReg.WhqlSigned } else { "<unset>" }))
            Write-Host ("  BCD {{current}}    : hypervisorlaunchtype={0}, vsmlaunchtype={1}, testsigning={2}, nointegritychecks={3}" -f `
                $bcdState.hypervisorlaunchtype, $bcdState.vsmlaunchtype, $bcdState.testsigning, $bcdState.nointegritychecks)
            Write-Host ("  Rescue BCD       : {0} -> {1}" -f $script:RescueTag, $(if ($bcdState.rescue_guid) { $bcdState.rescue_guid } else { "<not created>" }))
            Write-Host ("  BitLocker C:     : ProtectionOn={0}, TPM={1}, PCR0/4={2}, PreventDeviceEncryption={3}" -f `
                $blStatus.protection_on, $blStatus.tpm_protector, $blStatus.pcr_0_or_4_active, $blStatus.prevent_encryption)
            if ($drift.Count -gt 0) {
                foreach ($d in $drift) {
                    Write-SwitchWarn "DRIFT: $d"
                }
            } else {
                Write-Host "  Sync State       : IN SYNC" -ForegroundColor Green
            }
        }
    } finally {
        Dismount-WinEspSafe -EspInfo $espInfo
    }
    exit 0
}

# ===========================================================================
# Mode 2: -TargetProfile (Switch Profile Safely)
# ===========================================================================
$isWhql = [bool]$WhqlSigned
$spec = Get-ProfileSpec -ProfileName $TargetProfile -IsWhqlSigned $isWhql

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator
)
if (-not $isAdmin -and -not $DryRun) {
    throw "Switching boot profiles requires an elevated Administrator PowerShell session."
}

Write-SwitchStep "Switching AsiWin boot profile -> $($spec.BootProfile) (slug=$($spec.ProfileSlug), win_flags=$($spec.WinFlags), WhqlSigned=$isWhql, DryRun=$DryRun)"
Write-SwitchLog "=== Profile switch start: Target=$($spec.BootProfile) slug=$($spec.ProfileSlug) win_flags=$($spec.WinFlags) WhqlSigned=$isWhql ==="

if ($TargetProfile -eq "SecurityDevNV2" -and -not $isWhql) {
    Write-SwitchWarn "SecurityDevNV2 requested without -WhqlSigned: vsmlaunchtype will stay OFF (and HVCI=0) to prevent 0x7B BSOD on test-signed AppleAns.sys. Pass -WhqlSigned once drivers carry Microsoft WHQL/Attestation signatures."
}

$espInfo = $null
try {
    # 1. Mount WINESP safely & update WINESP:\EFI\ASIWIN\boot.cfg atomically
    $espInfo = Mount-WinEspSafe -OverrideDrive $EspDrive
    if (-not $espInfo.DriveLetter) {
        if ($DryRun) {
            Write-SwitchWarn "[DryRun] WINESP not mounted (elevation may be needed); showing planned boot.cfg for <WINESP>:\EFI\ASIWIN\boot.cfg:"
            $preview = Render-BootCfgContent -ExistingPath "" -Spec $spec
            foreach ($ln in ($preview -split "`n")) {
                if ($ln) { Write-Host "    $ln" -ForegroundColor DarkGray }
            }
        } else {
            throw "Could not locate or mount WINESP partition. Pass -EspDrive <letter> if WINESP is already mounted."
        }
    } else {
        Write-SwitchStep "Mounted WINESP at $($espInfo.DriveLetter): (source=$($espInfo.Source))"
        Write-BootCfgAtomic -EspDriveLetter $espInfo.DriveLetter -Spec $spec
    }

    # 2. Update live BCD + guarantee {asiwin-thin-el2} rescue entry exists
    Write-SwitchStep "Updating BCD ({current} & {default}) and ensuring $($script:RescueTag) rescue entry..."
    [void](Ensure-RescueBcdEntry -IsWhqlSigned $isWhql)

    foreach ($tid in @("{current}", "{default}")) {
        Invoke-SwitchCmd "bcdedit.exe" @("/set", $tid, "hypervisorlaunchtype", $spec.HypervisorLaunchType) | Out-Null
        Invoke-SwitchCmd "bcdedit.exe" @("/set", $tid, "vsmlaunchtype", $spec.VsmLaunchType) -IgnoreExitCode | Out-Null
        if ($isWhql) {
            Invoke-SwitchCmd "bcdedit.exe" @("/set", $tid, "testsigning", "off") | Out-Null
            Invoke-SwitchCmd "bcdedit.exe" @("/set", $tid, "nointegritychecks", "off") -IgnoreExitCode | Out-Null
        } else {
            Invoke-SwitchCmd "bcdedit.exe" @("/set", $tid, "testsigning", "on") | Out-Null
            Invoke-SwitchCmd "bcdedit.exe" @("/set", $tid, "nointegritychecks", "on") -IgnoreExitCode | Out-Null
        }
    }

    # 3. Update AsiWinBootGuard via harden_windows_update.ps1
    $hardenScript = Resolve-HardenScriptPath -ExplicitPath $BootGuardInstallerPath
    if (-not $hardenScript) {
        throw "Could not locate harden_windows_update.ps1 (checked $PSScriptRoot and C:\AsiWin\). Pass -BootGuardInstallerPath."
    }
    Write-SwitchStep "Updating AsiWinBootGuard via $hardenScript..."
    $hardenArgs = @(
        "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
        "-File", $hardenScript,
        "-Online",
        "-BootProfile", $spec.BootProfile
    )
    if ($isWhql) { $hardenArgs += "-WhqlSigned" }
    if ($DryRun) {
        Write-Host "  [DryRun] powershell.exe $($hardenArgs -join ' ') -WhatIf" -ForegroundColor DarkGray
    } else {
        Invoke-SwitchCmd "powershell.exe" $hardenArgs | Out-Null
    }

    # 4. BitLocker protection check (suspend for 1 reboot if PCR 0/4 active)
    Write-SwitchStep "Checking BitLocker protection status on C: before reboot..."
    $bl = Get-BitLockerCStatus
    if ($bl.protection_on -and $bl.pcr_0_or_4_active) {
        Write-SwitchWarn "BitLocker protection is ON on C: with PCR 0/4 active (profile=$($bl.pcr_profile_raw))."
        Write-SwitchStep "Suspending BitLocker protectors on C: for 1 reboot so new EL2 win_flags ($($spec.WinFlags)) boots cleanly..."
        Invoke-SwitchCmd "manage-bde.exe" @("-protectors", "-disable", "C:", "-RebootCount", "1") | Out-Null
        Write-SwitchLog "Suspended BitLocker protectors on C: for 1 reboot (PCR=$($bl.pcr_profile_raw))"
    } elseif ($bl.protection_on) {
        Write-SwitchStep "BitLocker protection is ON on C: (PCR profile=$($bl.pcr_profile_raw); PCR 0/4 not bound -- no suspension required)."
    } else {
        Write-SwitchStep "BitLocker protection is OFF on C: (PreventDeviceEncryption=$($bl.prevent_encryption))."
    }

    Write-SwitchLog "=== Profile switch complete: $($spec.BootProfile) (win_flags=$($spec.WinFlags)) ==="
    Write-Host ""
    Write-SwitchStep "Profile switch to $($spec.BootProfile) ($($spec.ProfileSlug)) prepared successfully."
    Write-Host "  EL2 win_flags        : $($spec.WinFlags)" -ForegroundColor Green
    Write-Host "  hypervisorlaunchtype : $($spec.HypervisorLaunchType)" -ForegroundColor Green
    Write-Host "  vsmlaunchtype        : $($spec.VsmLaunchType)" -ForegroundColor Green
    Write-Host "  Rescue BCD entry     : $($script:RescueTag) (hypervisorlaunchtype=off)" -ForegroundColor Green
} finally {
    Dismount-WinEspSafe -EspInfo $espInfo
}

if ($DryRun) {
    Write-SwitchStep "[DryRun] Complete -- zero changes were made to disk, BCD, registry, or BitLocker."
    exit 0
}

if (-not $NoRebootPrompt -and [Environment]::UserInteractive) {
    Write-Host ""
    $ans = Read-Host "A reboot is required to activate $($spec.BootProfile). Reboot now? [y/N]"
    if ($ans -match '^(?i)y(es)?$') {
        Write-SwitchStep "Initiating clean Windows reboot..."
        Restart-Computer -Force
    } else {
        Write-SwitchStep "Reboot deferred. Changes will take effect on next restart."
    }
}

exit 0
