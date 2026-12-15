<#
.SYNOPSIS
    Windows Update Hardening & Dual-Profile EL2 Boot Guard for Native Windows 11 ARM64 on Apple Silicon.

.DESCRIPTION
    Protects native Windows 11 ARM64 installations running under the AsiWin EL2
    hypervisor (M1 / M2 / M4 / M4 Max) from Windows Update regressions across BOTH
    canonical AsiWin boot profiles:

      - GamingThinEL2 (slug: gaming_wx, default, win_flags=0x0000000793cf13bf):
          * hypervisorlaunchtype=off, vsmlaunchtype=off (plus locale-independent
            BCD registry sweep of elements 250000f0 / 250000f4 across all entries)
          * VBS/HVCI=0 (EnableVirtualizationBasedSecurity=0,
            HypervisorEnforcedCodeIntegrity=0, CredentialGuard=0, LsaCfgFlags=0)
          * EnforceHypervisorOff=1 persisted in HKLM:\SOFTWARE\AsiWin\BootGuard
          * testsigning=on + nointegritychecks=on when -WhqlSigned is NOT set
          * MoSetup & LabConfig Feature Update bypasses

      - SecurityDevNV2 (slug: security_nv2, win_flags=0x00000007f3cf13bf):
          * Preserves hypervisorlaunchtype=auto for native Hyper-V / WSL2 / VBS
          * Sets vsmlaunchtype=auto ONLY when -WhqlSigned is verified; otherwise
            forces vsmlaunchtype=off (with logged warning) and HVCI=0 to prevent
            0x7B INACCESSIBLE_BOOT_DEVICE BSOD on test-signed AppleAns.sys
          * EnforceHypervisorOff=0 persisted in HKLM:\SOFTWARE\AsiWin\BootGuard
          * Ensures fallback rescue BCD entry {asiwin-thin-el2} exists and stays
            locked at hypervisorlaunchtype=off, vsmlaunchtype=off
          * Keeps MoSetup & LabConfig Feature Update bypasses active

    BitLocker Safe Default:
      Sets HKLM\SYSTEM\CurrentControlSet\Control\BitLocker\PreventDeviceEncryption = 1
      unless -VaultVerified is explicitly specified (or previously recorded for a
      verified ASIWIN_EL2_VAULT partition), preventing Win11 24H2+ silent BitLocker brick.

    Supports BOTH:
      - Online live Windows 11 execution (default parameter set; works with OR without -Online)
      - Offline servicing (-OfflineRoot <drive>, e.g. W:\ + optional -BcdStore S:\EFI\Microsoft\Boot\BCD)

.EXAMPLE
    # Online hardening with legacy zero-arg invocation (defaults to -Online -BootProfile GamingThinEL2)
    powershell.exe -ExecutionPolicy Bypass -File .\harden_windows_update.ps1

.EXAMPLE
    # Explicit Online hardening in GamingThinEL2 (Tier-B test-signed drivers)
    powershell.exe -ExecutionPolicy Bypass -File .\harden_windows_update.ps1 -Online -BootProfile GamingThinEL2

.EXAMPLE
    # Online hardening in SecurityDevNV2 after WHQL/Attestation driver signing
    powershell.exe -ExecutionPolicy Bypass -File .\harden_windows_update.ps1 -Online -BootProfile SecurityDevNV2 -WhqlSigned

.EXAMPLE
    # Offline hardening against mounted NVMe Windows volume W:\ and WINESP S:\
    powershell.exe -ExecutionPolicy Bypass -File .\harden_windows_update.ps1 `
        -OfflineRoot "W:\" `
        -BcdStore "S:\EFI\Microsoft\Boot\BCD" `
        -BootProfile GamingThinEL2
#>
[CmdletBinding(DefaultParameterSetName = "Online", SupportsShouldProcess = $true)]
param(
    [Parameter(Mandatory = $true, ParameterSetName = "Offline")]
    [ValidateNotNullOrEmpty()]
    [string]$OfflineRoot,

    [Parameter(Mandatory = $false, ParameterSetName = "Offline")]
    [string]$BcdStore = "",

    [Parameter(Mandatory = $false, ParameterSetName = "Online")]
    [switch]$Online,

    [Parameter(Mandatory = $false)]
    [ValidateSet("GamingThinEL2", "SecurityDevNV2")]
    [string]$BootProfile = "GamingThinEL2",

    [Parameter(Mandatory = $false)]
    [switch]$WhqlSigned,

    [Parameter(Mandatory = $false)]
    [switch]$VaultVerified,

    [Parameter(Mandatory = $false)]
    [switch]$SkipBcd
)

$ErrorActionPreference = "Stop"

$script:RescueTag = "{asiwin-thin-el2}"
$script:RescueDescription = "Windows 11 ARM64 (AsiWin Thin-EL2 Rescue {asiwin-thin-el2})"
$script:OnlineLogPath = Join-Path (if ($env:SystemRoot) { $env:SystemRoot } else { "C:\Windows" }) "Logs\AsiWinBootGuard.log"

function Get-AsiWinProfileSpec([string]$ProfileName, [bool]$IsWhqlSigned) {
    if ($ProfileName -eq "SecurityDevNV2") {
        $vsm = if ($IsWhqlSigned) { "auto" } else { "off" }
        return @{
            BootProfile          = "SecurityDevNV2"
            Slug                 = "security_nv2"
            WinFlags             = "0x00000007f3cf13bf"
            EnforceHypervisorOff = 0
            HypervisorLaunchType = "auto"
            VsmLaunchType        = $vsm
        }
    }
    return @{
        BootProfile          = "GamingThinEL2"
        Slug                 = "gaming_wx"
        WinFlags             = "0x0000000793cf13bf"
        EnforceHypervisorOff = 1
        HypervisorLaunchType = "off"
        VsmLaunchType        = "off"
    }
}

function Write-GuardStep([string]$Message) {
    Write-Host "[AsiWin-Guard] $Message" -ForegroundColor Cyan
}

function Write-GuardLogLine([string]$Line, [string]$LogFile = $script:OnlineLogPath) {
    if ($WhatIfPreference -or -not $LogFile) {
        return
    }
    try {
        $dir = Split-Path -Parent $LogFile
        if ($dir -and -not (Test-Path -LiteralPath $dir)) {
            New-Item -ItemType Directory -Path $dir -Force | Out-Null
        }
        $stamp = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
        Add-Content -Path $LogFile -Value "[$stamp] $Line" -Encoding UTF8
        if ((Get-Item -LiteralPath $LogFile).Length -gt 262144) {
            $tail = Get-Content -Path $LogFile -Tail 500
            Set-Content -Path $LogFile -Value $tail -Encoding UTF8
        }
    } catch {
        # Never abort hardening if log file is temporarily locked
    }
}

function Invoke-GuardCmd(
    [string]$Exe,
    [string[]]$Arguments,
    [switch]$IgnoreExitCode,
    [switch]$CaptureOutput,
    [string]$LogFile = ""
) {
    $cmdLine = "$Exe $($Arguments -join ' ')"
    Write-Host "  > $cmdLine" -ForegroundColor DarkGray
    if ($WhatIfPreference) {
        if ($CaptureOutput) {
            return @{ ExitCode = 0; Output = "" }
        }
        return 0
    }
    $rawOut = & $Exe @Arguments 2>&1
    $rc = $LASTEXITCODE
    $textOut = (@($rawOut) | ForEach-Object { $_.ToString() }) -join [Environment]::NewLine
    if ($LogFile) {
        Write-GuardLogLine -Line "CMD rc=${rc}: $cmdLine" -LogFile $LogFile
        if ($textOut.Trim()) {
            foreach ($ol in ($textOut -split "\r?\n")) {
                if ($ol.Trim()) {
                    Write-GuardLogLine -Line "  | $ol" -LogFile $LogFile
                }
            }
        }
    } elseif ($textOut.Trim() -and -not $CaptureOutput) {
        Write-Host $textOut
    }
    if (-not $IgnoreExitCode -and $rc -ne 0) {
        throw "Command failed with exit code ${rc}: $cmdLine`n$textOut"
    }
    if ($CaptureOutput) {
        return @{ ExitCode = $rc; Output = $textOut }
    }
    return $rc
}

function Normalize-RootPath([string]$Path) {
    $trimmed = $Path.TrimEnd('\', '/')
    # Preserve root backslash for bare drive letters ("W:" -> "W:\") so Join-Path never yields drive-relative paths in PS 5.1
    if ($trimmed -match '^[A-Za-z]:$') {
        return "$trimmed\"
    }
    return $trimmed
}

function Invoke-UnloadOfflineHive([string]$HiveKey) {
    $unloaded = $false
    for ($attempt = 1; $attempt -le 6; $attempt++) {
        [GC]::Collect()
        [GC]::WaitForPendingFinalizers()
        [GC]::Collect()
        Start-Sleep -Milliseconds (250 * $attempt)
        & reg.exe unload $HiveKey 2>&1 | Out-Null
        if ($LASTEXITCODE -eq 0) {
            $unloaded = $true
            break
        }
        # If the key is already absent, treat as cleanly unloaded
        if (-not (Test-Path -LiteralPath "Registry::$HiveKey")) {
            $unloaded = $true
            break
        }
    }
    if (-not $unloaded) {
        Write-Warning "Failed to unload offline hive '$HiveKey' after 6 attempts; check for lingering registry handles."
    }
}

function Set-RegDword([string]$Path, [string]$Name, [int]$Value) {
    if ($WhatIfPreference) {
        Write-Host "  [WhatIf] REG_DWORD $Path\$Name = $Value" -ForegroundColor DarkGray
        return
    }
    if (-not (Test-Path -LiteralPath $Path)) {
        $created = New-Item -Path $Path -Force
        if ($created -is [System.IDisposable]) { $created.Dispose() }
    }
    New-ItemProperty -Path $Path -Name $Name -Value $Value -PropertyType DWord -Force | Out-Null
}

function Set-RegString([string]$Path, [string]$Name, [string]$Value) {
    if ($WhatIfPreference) {
        Write-Host "  [WhatIf] REG_SZ    $Path\$Name = $Value" -ForegroundColor DarkGray
        return
    }
    if (-not (Test-Path -LiteralPath $Path)) {
        $created = New-Item -Path $Path -Force
        if ($created -is [System.IDisposable]) { $created.Dispose() }
    }
    New-ItemProperty -Path $Path -Name $Name -Value $Value -PropertyType String -Force | Out-Null
}

function Remove-RegValueIfPresent([string]$Path, [string]$Name) {
    if ($WhatIfPreference) {
        Write-Host "  [WhatIf] REMOVE    $Path\$Name" -ForegroundColor DarkGray
        return
    }
    if (Test-Path -LiteralPath $Path) {
        Remove-ItemProperty -Path $Path -Name $Name -ErrorAction SilentlyContinue
    }
}

function Find-ThinEl2RescueBcdGuid([string]$StorePath) {
    # 1. Check live registry BCD Objects directly (100% locale-independent: 12000004 = BcdLibraryString_Description)
    if (-not $StorePath) {
        try {
            $storedGuid = (Get-ItemProperty -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -Name "RescueBcdGuid" -ErrorAction SilentlyContinue).RescueBcdGuid
            if ($storedGuid -and $storedGuid -match '^\{[0-9A-Fa-f-]{36}\}$') {
                if (Test-Path -LiteralPath "HKLM:\BCD00000000\Objects\$storedGuid") {
                    return $storedGuid
                }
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
    }

    # 2. Fallback / Offline store scan via bcdedit /enum /v (UUIDs + descriptions)
    $enumArgs = @()
    if ($StorePath) { $enumArgs += @("/store", $StorePath) }
    $enumArgs += @("/enum", "all", "/v")
    $res = Invoke-GuardCmd "bcdedit.exe" $enumArgs -IgnoreExitCode -CaptureOutput
    if ($res.ExitCode -eq 0 -and $res.Output) {
        $currentGuid = ""
        foreach ($line in ($res.Output -split "\r?\n")) {
            if ($line -match '^\s*\S+\s+(\{[0-9A-Fa-f-]{36}\})\s*$') {
                $currentGuid = $Matches[1]
            } elseif ($currentGuid -and ($line -like "*$($script:RescueTag)*" -or $line -like "*AsiWin Thin-EL2 Rescue*")) {
                return $currentGuid
            }
        }
    }
    return ""
}

function Ensure-ThinEl2RescueBcdEntry(
    [string]$StorePath,
    [string]$SourceEntryId,
    [bool]$IsWhqlSigned,
    [bool]$CreateIfMissing,
    [string]$LogFile = ""
) {
    $baseArgs = if ($StorePath) { @("/store", $StorePath) } else { @() }
    $rescueGuid = Find-ThinEl2RescueBcdGuid -StorePath $StorePath

    if (-not $rescueGuid -and $CreateIfMissing) {
        Write-GuardStep "Creating fallback Thin-EL2 rescue BCD entry $($script:RescueTag)..."
        if ($WhatIfPreference) {
            Write-Host "  [WhatIf] bcdedit $($baseArgs -join ' ') /copy $SourceEntryId /d `"$($script:RescueDescription)`"" -ForegroundColor DarkGray
            return "{whatif-asiwin-thin-el2}"
        }
        $copyRes = Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/copy", $SourceEntryId, "/d", $script:RescueDescription)) -CaptureOutput -LogFile $LogFile
        if ($copyRes.Output -match '(\{[0-9A-Fa-f-]{36}\})') {
            $rescueGuid = $Matches[1]
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/displayorder", $rescueGuid, "/addlast")) -IgnoreExitCode -LogFile $LogFile | Out-Null
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", "{bootmgr}", "timeout", "5")) -IgnoreExitCode -LogFile $LogFile | Out-Null
        } else {
            Write-Warning "Could not parse GUID from bcdedit /copy output when creating $($script:RescueTag) rescue entry."
            return ""
        }
    }

    if ($rescueGuid) {
        Write-GuardStep "Locking fallback rescue BCD entry $($script:RescueTag) ($rescueGuid) to hypervisorlaunchtype=off, vsmlaunchtype=off..."
        Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $rescueGuid, "hypervisorlaunchtype", "off")) -LogFile $LogFile | Out-Null
        Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $rescueGuid, "vsmlaunchtype", "off")) -IgnoreExitCode -LogFile $LogFile | Out-Null
        if ($IsWhqlSigned) {
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $rescueGuid, "testsigning", "off")) -IgnoreExitCode -LogFile $LogFile | Out-Null
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $rescueGuid, "nointegritychecks", "off")) -IgnoreExitCode -LogFile $LogFile | Out-Null
        } else {
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $rescueGuid, "testsigning", "on")) -IgnoreExitCode -LogFile $LogFile | Out-Null
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $rescueGuid, "nointegritychecks", "on")) -IgnoreExitCode -LogFile $LogFile | Out-Null
        }
        if (-not $StorePath) {
            Set-RegString -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -Name "RescueBcdGuid" -Value $rescueGuid
            Set-RegString -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -Name "RescueBcdAlias" -Value $script:RescueTag
        }
    }
    return $rescueGuid
}

function Invoke-BcdRegistrySweepOffline([string]$StorePath, [bool]$SweepHypervisor, [bool]$SweepVsm, [string]$LogFile = "") {
    if ($WhatIfPreference -or -not $StorePath -or -not (Test-Path -LiteralPath $StorePath)) {
        return 0
    }
    $bcdKey = "HKLM\ASIWIN_GUARD_BCD"
    $hypTargets = @()
    $vsmTargets = @()
    if (Test-Path -LiteralPath "Registry::$bcdKey") {
        Invoke-UnloadOfflineHive -HiveKey $bcdKey
    }
    $loaded = $false
    try {
        & reg.exe load $bcdKey $StorePath 2>&1 | Out-Null
        if ($LASTEXITCODE -eq 0) {
            $loaded = $true
            $objsRoot = "Registry::$bcdKey\Objects"
            if (Test-Path -LiteralPath $objsRoot) {
                $objKeys = @(Get-ChildItem -LiteralPath $objsRoot -ErrorAction SilentlyContinue)
                foreach ($ok in $objKeys) {
                    $guid = $ok.PSChildName
                    if ($ok -is [System.IDisposable]) { $ok.Dispose() }
                    if ($guid -notmatch '^\{[0-9A-Fa-f-]{36}\}$') { continue }
                    if ($SweepHypervisor) {
                        $hypPath = "$objsRoot\$guid\Elements\250000f0"
                        if (Test-Path -LiteralPath $hypPath) {
                            $raw = (Get-ItemProperty -LiteralPath $hypPath -Name "Element" -ErrorAction SilentlyContinue).Element
                            if ($raw -is [byte[]]) {
                                foreach ($b in $raw) {
                                    if ($b -ne 0) { $hypTargets += $guid; break }
                                }
                            }
                        }
                    }
                    if ($SweepVsm) {
                        $vsmPath = "$objsRoot\$guid\Elements\250000f4"
                        if (Test-Path -LiteralPath $vsmPath) {
                            $rawV = (Get-ItemProperty -LiteralPath $vsmPath -Name "Element" -ErrorAction SilentlyContinue).Element
                            if ($rawV -is [byte[]]) {
                                foreach ($b in $rawV) {
                                    if ($b -ne 0) { $vsmTargets += $guid; break }
                                }
                            }
                        }
                    }
                }
            }
        }
    } finally {
        if ($loaded) {
            Invoke-UnloadOfflineHive -HiveKey $bcdKey
        }
    }

    $repaired = 0
    foreach ($g in $hypTargets) {
        if ((Invoke-GuardCmd "bcdedit.exe" @("/store", $StorePath, "/set", $g, "hypervisorlaunchtype", "off") -IgnoreExitCode -LogFile $LogFile) -eq 0) {
            $repaired++
        }
    }
    foreach ($g in $vsmTargets) {
        [void](Invoke-GuardCmd "bcdedit.exe" @("/store", $StorePath, "/set", $g, "vsmlaunchtype", "off") -IgnoreExitCode -LogFile $LogFile)
    }
    return $repaired
}

function Get-BootGuardScriptContent([string]$DefaultProfile, [bool]$IsWhqlSigned) {
    $whqlLiteral = if ($IsWhqlSigned) { '$true' } else { '$false' }
    $profileLiteral = if ($DefaultProfile -eq "SecurityDevNV2") { "SecurityDevNV2" } else { "GamingThinEL2" }
    return @"
<#
.SYNOPSIS
    AsiWin EL2 Boot Guard (installed at C:\Windows\System32\AsiWinBootGuard.ps1).
    Triggered at System Startup, Shutdown/Reboot, and Windows Update completion.
    Enforces the active AsiWin boot profile (GamingThinEL2 or SecurityDevNV2),
    protects {asiwin-thin-el2} fallback rescue entry, maintains MoSetup Feature
    Update compatibility, and logs all actions to C:\Windows\Logs\AsiWinBootGuard.log.
#>
param(
    [ValidateSet("GamingThinEL2", "SecurityDevNV2")]
    [string]`$BootProfile = "$profileLiteral",

    [switch]`$WhqlSigned = $whqlLiteral
)

`$ErrorActionPreference = "Continue"

`$sysRoot = if (`$env:SystemRoot) { `$env:SystemRoot } else { "C:\Windows" }
`$logDir = Join-Path `$sysRoot "Logs"
`$logPath = Join-Path `$logDir "AsiWinBootGuard.log"
if (-not (Test-Path -LiteralPath `$logDir)) {
    New-Item -ItemType Directory -Path `$logDir -Force | Out-Null
}

function Write-GuardLog([string]`$Line) {
    `$stamp = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
    try {
        Add-Content -Path `$logPath -Value "[`$stamp] `$Line" -Encoding UTF8
        if ((Get-Item -LiteralPath `$logPath).Length -gt 262144) {
            `$tail = Get-Content -Path `$logPath -Tail 500
            Set-Content -Path `$logPath -Value `$tail -Encoding UTF8
        }
    } catch {
        # Never fail boot/shutdown if log is locked
    }
}

# Read persisted runtime policy from HKLM:\SOFTWARE\AsiWin\BootGuard unless caller explicitly overrode params
`$effectiveProfile = `$BootProfile
`$effectiveWhql = [bool]`$WhqlSigned
`$enforceHypOff = if (`$effectiveProfile -eq "GamingThinEL2") { 1 } else { 0 }
`$persistedRescueGuid = ""

try {
    `$bgProps = Get-ItemProperty -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -ErrorAction SilentlyContinue
    if (`$null -ne `$bgProps) {
        if (-not `$PSBoundParameters.ContainsKey("BootProfile") -and `$bgProps.BootProfile) {
            if (`$bgProps.BootProfile -eq "GamingThinEL2" -or `$bgProps.BootProfile -eq "SecurityDevNV2") {
                `$effectiveProfile = [string]`$bgProps.BootProfile
            }
        }
        if (-not `$PSBoundParameters.ContainsKey("WhqlSigned") -and `$null -ne `$bgProps.WhqlSigned) {
            `$effectiveWhql = ([int]`$bgProps.WhqlSigned -ne 0)
        }
        if (`$null -ne `$bgProps.EnforceHypervisorOff) {
            `$enforceHypOff = [int]`$bgProps.EnforceHypervisorOff
        } else {
            `$enforceHypOff = if (`$effectiveProfile -eq "GamingThinEL2") { 1 } else { 0 }
        }
        if (`$bgProps.RescueBcdGuid) {
            `$persistedRescueGuid = [string]`$bgProps.RescueBcdGuid
        }
    }
} catch {}

# Fail-safe: GamingThinEL2 always enforces hypervisor off
if (`$effectiveProfile -eq "GamingThinEL2") {
    `$enforceHypOff = 1
}

`$bcdedit = Join-Path `$sysRoot "System32\bcdedit.exe"
if (-not (Test-Path -LiteralPath `$bcdedit)) { `$bcdedit = "bcdedit.exe" }

function Invoke-BcdSet([string]`$TargetId, [string]`$Key, [string]`$Val) {
    `$lastOut = ""
    for (`$try = 0; `$try -lt 2; `$try++) {
        `$raw = & `$bcdedit /set `$TargetId `$Key `$Val 2>&1
        if (`$LASTEXITCODE -eq 0) { return 0 }
        `$lastOut = (@(`$raw) | ForEach-Object { `$_.ToString() }) -join " | "
        Start-Sleep -Milliseconds 150
    }
    Write-GuardLog "WARN: bcdedit /set `$TargetId `$Key `$Val failed (rc=`$LASTEXITCODE): `$lastOut"
    return `$LASTEXITCODE
}

function Set-LiveRegDword([string]`$Path, [string]`$Name, [int]`$Value) {
    try {
        if (-not (Test-Path -LiteralPath `$Path)) {
            `$k = New-Item -Path `$Path -Force
            if (`$k -is [System.IDisposable]) { `$k.Dispose() }
        }
        New-ItemProperty -Path `$Path -Name `$Name -Value `$Value -PropertyType DWord -Force | Out-Null
    } catch {
        Write-GuardLog "WARN: Failed to set `$Path\`$Name=`$Value : `$_"
    }
}

function Find-OrCreateRescueGuid([bool]`$CreateIfMissing) {
    `$rescueTag = "{asiwin-thin-el2}"
    `$rescueDesc = "Windows 11 ARM64 (AsiWin Thin-EL2 Rescue {asiwin-thin-el2})"
    `$bcdObjectsRoot = "HKLM:\BCD00000000\Objects"

    if (`$persistedRescueGuid -and `$persistedRescueGuid -match '^\{[0-9A-Fa-f-]{36}\}$') {
        if (Test-Path -LiteralPath "`$bcdObjectsRoot\`$persistedRescueGuid") {
            return `$persistedRescueGuid
        }
    }

    try {
        if (Test-Path -LiteralPath `$bcdObjectsRoot) {
            `$objKeys = @(Get-ChildItem -LiteralPath `$bcdObjectsRoot -ErrorAction SilentlyContinue)
            foreach (`$ok in `$objKeys) {
                `$guid = `$ok.PSChildName
                if (`$ok -is [System.IDisposable]) { `$ok.Dispose() }
                if (`$guid -notmatch '^\{[0-9A-Fa-f-]{36}\}$') { continue }
                `$descPath = "`$bcdObjectsRoot\`$guid\Elements\12000004"
                if (Test-Path -LiteralPath `$descPath) {
                    `$desc = (Get-ItemProperty -LiteralPath `$descPath -Name "Element" -ErrorAction SilentlyContinue).Element
                    if (`$desc -and (`$desc -like "*`$rescueTag*" -or `$desc -like "*AsiWin Thin-EL2 Rescue*")) {
                        return `$guid
                    }
                }
            }
        }
    } catch {}

    if (`$CreateIfMissing) {
        `$copyRaw = & `$bcdedit /copy "{current}" /d `$rescueDesc 2>&1
        `$copyText = (@(`$copyRaw) | ForEach-Object { `$_.ToString() }) -join " "
        if (`$LASTEXITCODE -eq 0 -and `$copyText -match '(\{[0-9A-Fa-f-]{36}\})') {
            `$newGuid = `$Matches[1]
            & `$bcdedit /displayorder `$newGuid /addlast 2>&1 | Out-Null
            try {
                New-ItemProperty -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -Name "RescueBcdGuid" -Value `$newGuid -PropertyType String -Force | Out-Null
            } catch {}
            Write-GuardLog "Created missing {asiwin-thin-el2} rescue BCD entry: `$newGuid"
            return `$newGuid
        } else {
            Write-GuardLog "WARN: Failed to create {asiwin-thin-el2} rescue BCD entry (rc=`$LASTEXITCODE): `$copyText"
        }
    }
    return ""
}

# Always keep Feature Update MoSetup bypass active in both profiles
Set-LiveRegDword -Path "HKLM:\SYSTEM\Setup\MoSetup" -Name "AllowUpgradesWithUnsupportedTPMOrCPU" -Value 1

`$bcdRepairedCount = 0
`$vsmRepairedCount = 0

if (`$effectiveProfile -eq "SecurityDevNV2" -and `$enforceHypOff -eq 0) {
    # =========================================================================
    # Profile B: SecurityDevNV2 (security_nv2, win_flags=0x00000007f3cf13bf)
    # =========================================================================
    `$rcHypCur = Invoke-BcdSet "{current}" "hypervisorlaunchtype" "auto"
    `$rcHypDef = Invoke-BcdSet "{default}" "hypervisorlaunchtype" "auto"

    if (`$effectiveWhql) {
        `$rcVsmCur = Invoke-BcdSet "{current}" "vsmlaunchtype" "auto"
        `$rcVsmDef = Invoke-BcdSet "{default}" "vsmlaunchtype" "auto"
        `$vsmState = "auto (cur=`$rcVsmCur, def=`$rcVsmDef)"
        `$signState = "preserved-off (WhqlSigned)"
    } else {
        Write-GuardLog "WARNING: SecurityDevNV2 active without WHQL-signed drivers; enforcing vsmlaunchtype=off and HVCI=0 to prevent 0x7B BSOD on test-signed AppleAns.sys"
        `$rcVsmCur = Invoke-BcdSet "{current}" "vsmlaunchtype" "off"
        `$rcVsmDef = Invoke-BcdSet "{default}" "vsmlaunchtype" "off"
        `$vsmState = "forced-off-tierB (cur=`$rcVsmCur, def=`$rcVsmDef)"

        # Locale-independent sweep of 250000f4 (vsmlaunchtype) so WU cannot enable HVCI on test-signed AppleAns.sys
        try {
            `$bcdObjectsRoot = "HKLM:\BCD00000000\Objects"
            if (Test-Path -LiteralPath `$bcdObjectsRoot) {
                `$objKeys = @(Get-ChildItem -LiteralPath `$bcdObjectsRoot -ErrorAction SilentlyContinue)
                foreach (`$ok in `$objKeys) {
                    `$guid = `$ok.PSChildName
                    if (`$ok -is [System.IDisposable]) { `$ok.Dispose() }
                    if (`$guid -notmatch '^\{[0-9A-Fa-f-]{36}\}$') { continue }
                    `$vsmElemPath = "`$bcdObjectsRoot\`$guid\Elements\250000f4"
                    if (Test-Path -LiteralPath `$vsmElemPath) {
                        `$rawVsm = (Get-ItemProperty -LiteralPath `$vsmElemPath -Name "Element" -ErrorAction SilentlyContinue).Element
                        `$vsmNonZero = `$false
                        if (`$rawVsm -is [byte[]]) {
                            foreach (`$b in `$rawVsm) {
                                if (`$b -ne 0) { `$vsmNonZero = `$true; break }
                            }
                        }
                        if (`$vsmNonZero) {
                            if ((Invoke-BcdSet `$guid "vsmlaunchtype" "off") -eq 0) { `$vsmRepairedCount++ }
                        }
                    }
                }
            }
        } catch {}

        # Keep HVCI off and test signing + nointegritychecks on for Tier-B AppleAns.sys
        Set-LiveRegDword -Path "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity" -Name "Enabled" -Value 0
        `$rcTs = Invoke-BcdSet "{current}" "testsigning" "on"
        [void](Invoke-BcdSet "{default}" "testsigning" "on")
        `$rcNi = Invoke-BcdSet "{current}" "nointegritychecks" "on"
        [void](Invoke-BcdSet "{default}" "nointegritychecks" "on")
        `$signState = "enforced-on (ts=`$rcTs, ni=`$rcNi)"
    }

    # Guarantee {asiwin-thin-el2} fallback rescue entry exists and stays hypervisorlaunchtype=off
    `$rescueGuid = Find-OrCreateRescueGuid -CreateIfMissing `$true
    `$rescueState = "missing"
    if (`$rescueGuid) {
        `$rcRH = Invoke-BcdSet `$rescueGuid "hypervisorlaunchtype" "off"
        `$rcRV = Invoke-BcdSet `$rescueGuid "vsmlaunchtype" "off"
        if (-not `$effectiveWhql) {
            [void](Invoke-BcdSet `$rescueGuid "testsigning" "on")
            [void](Invoke-BcdSet `$rescueGuid "nointegritychecks" "on")
        }
        `$rescueState = "`$rescueGuid(hyp=`$rcRH,vsm=`$rcRV)"
    }

    Write-GuardLog "BootGuard pass complete [SecurityDevNV2]: hypervisorlaunchtype=auto (cur=`$rcHypCur, def=`$rcHypDef), vsmlaunchtype=`$vsmState (swept=`$vsmRepairedCount), signing=`$signState, rescue={asiwin-thin-el2}:`$rescueState, MoSetup=1"
} else {
    # =========================================================================
    # Profile A: GamingThinEL2 (gaming_wx, default, win_flags=0x0000000793cf13bf)
    # =========================================================================
    `$rcHypCur = Invoke-BcdSet "{current}" "hypervisorlaunchtype" "off"
    `$rcHypDef = Invoke-BcdSet "{default}" "hypervisorlaunchtype" "off"
    [void](Invoke-BcdSet "{current}" "vsmlaunchtype" "off")
    [void](Invoke-BcdSet "{default}" "vsmlaunchtype" "off")

    # Locale-independent BCD registry sweep (works identically on English, Russian, Japanese, etc.):
    #   250000f0 = BcdOSLoaderInteger_HypervisorLaunchType (0=Off, 1=Auto)
    #   250000f4 = BcdOSLoaderInteger_VsmLaunchType        (0=Off, 1=Auto)
    try {
        `$bcdObjectsRoot = "HKLM:\BCD00000000\Objects"
        if (Test-Path -LiteralPath `$bcdObjectsRoot) {
            `$objKeys = @(Get-ChildItem -LiteralPath `$bcdObjectsRoot -ErrorAction SilentlyContinue)
            foreach (`$ok in `$objKeys) {
                `$guid = `$ok.PSChildName
                if (`$ok -is [System.IDisposable]) { `$ok.Dispose() }
                if (`$guid -notmatch '^\{[0-9A-Fa-f-]{36}\}$') { continue }
                `$hypElemPath = "`$bcdObjectsRoot\`$guid\Elements\250000f0"
                if (Test-Path -LiteralPath `$hypElemPath) {
                    `$rawElem = (Get-ItemProperty -LiteralPath `$hypElemPath -Name "Element" -ErrorAction SilentlyContinue).Element
                    `$isNonZero = `$false
                    if (`$rawElem -is [byte[]]) {
                        foreach (`$b in `$rawElem) {
                            if (`$b -ne 0) { `$isNonZero = `$true; break }
                        }
                    }
                    if (`$isNonZero) {
                        if ((Invoke-BcdSet `$guid "hypervisorlaunchtype" "off") -eq 0) {
                            `$bcdRepairedCount++
                        }
                    }
                }
                `$vsmElemPath = "`$bcdObjectsRoot\`$guid\Elements\250000f4"
                if (Test-Path -LiteralPath `$vsmElemPath) {
                    `$rawVsm = (Get-ItemProperty -LiteralPath `$vsmElemPath -Name "Element" -ErrorAction SilentlyContinue).Element
                    `$vsmNonZero = `$false
                    if (`$rawVsm -is [byte[]]) {
                        foreach (`$b in `$rawVsm) {
                            if (`$b -ne 0) { `$vsmNonZero = `$true; break }
                        }
                    }
                    if (`$vsmNonZero) {
                        if ((Invoke-BcdSet `$guid "vsmlaunchtype" "off") -eq 0) {
                            `$vsmRepairedCount++
                        }
                    }
                }
            }
        }
    } catch {
        Write-GuardLog "WARN: BCD registry sweep encountered an error: `$_"
    }

    # Preserve testsigning + nointegritychecks ONLY when NOT running WHQL/Attestation-signed drivers
    `$testSignAction = "preserved-off (WhqlSigned)"
    if (-not `$effectiveWhql) {
        `$rcTs = Invoke-BcdSet "{current}" "testsigning" "on"
        [void](Invoke-BcdSet "{default}" "testsigning" "on")
        `$rcNi = Invoke-BcdSet "{current}" "nointegritychecks" "on"
        [void](Invoke-BcdSet "{default}" "nointegritychecks" "on")
        `$testSignAction = "enforced-on (ts=`$rcTs, ni=`$rcNi)"
    }

    # Re-assert VBS/HVCI disabled in live registry
    `$dwordRules = @(
        @{ Path = "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard"; Name = "EnableVirtualizationBasedSecurity"; Value = 0 },
        @{ Path = "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard"; Name = "RequirePlatformSecurityFeatures"; Value = 0 },
        @{ Path = "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard"; Name = "Locked"; Value = 0 },
        @{ Path = "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity"; Name = "Enabled"; Value = 0 },
        @{ Path = "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity"; Name = "Locked"; Value = 0 },
        @{ Path = "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity"; Name = "WasEnabledBy"; Value = 0 },
        @{ Path = "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\CredentialGuard"; Name = "Enabled"; Value = 0 },
        @{ Path = "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\KernelShadowStacks"; Name = "Enabled"; Value = 0 },
        @{ Path = "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\SystemGuard"; Name = "Enabled"; Value = 0 },
        @{ Path = "HKLM:\SYSTEM\CurrentControlSet\Control\Lsa"; Name = "LsaCfgFlags"; Value = 0 },
        @{ Path = "HKLM:\SOFTWARE\Policies\Microsoft\Windows\DeviceGuard"; Name = "EnableVirtualizationBasedSecurity"; Value = 0 },
        @{ Path = "HKLM:\SOFTWARE\Policies\Microsoft\Windows\DeviceGuard"; Name = "HypervisorEnforcedCodeIntegrity"; Value = 0 },
        @{ Path = "HKLM:\SOFTWARE\Policies\Microsoft\Windows\DeviceGuard"; Name = "LsaCfgFlags"; Value = 0 }
    )
    foreach (`$rule in `$dwordRules) {
        Set-LiveRegDword -Path `$rule.Path -Name `$rule.Name -Value `$rule.Value
    }

    Write-GuardLog "BootGuard pass complete [GamingThinEL2]: hypervisorlaunchtype=off (cur=`$rcHypCur, def=`$rcHypDef, sweptHyp=`$bcdRepairedCount, sweptVsm=`$vsmRepairedCount), signing=`$testSignAction, VBS/HVCI=0, MoSetup=1"
}

exit 0
"@
}

function Get-BootGuardTaskXml([string]$ProfileName, [bool]$IsWhqlSigned) {
    $argSuffix = " -BootProfile $ProfileName"
    if ($IsWhqlSigned) { $argSuffix += " -WhqlSigned" }
    return @"
<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.3" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Author>Apple Silicon Windows 11 Project</Author>
    <Description>Enforces the active AsiWin EL2 boot profile (GamingThinEL2 or SecurityDevNV2), protects {asiwin-thin-el2} fallback rescue entry, maintains MoSetup Feature Update compatibility, and prevents Windows Update regressions at Startup, Shutdown/Reboot, and Windows Update completion.</Description>
    <URI>\AsiWinBootGuard</URI>
  </RegistrationInfo>
  <Triggers>
    <BootTrigger>
      <Enabled>true</Enabled>
    </BootTrigger>
    <EventTrigger>
      <Enabled>true</Enabled>
      <Subscription>&lt;QueryList&gt;&lt;Query Id="0" Path="System"&gt;&lt;Select Path="System"&gt;*[System[(EventID=1074 or EventID=109)]]&lt;/Select&gt;&lt;/Query&gt;&lt;/QueryList&gt;</Subscription>
    </EventTrigger>
    <EventTrigger>
      <Enabled>true</Enabled>
      <Subscription>&lt;QueryList&gt;&lt;Query Id="0" Path="Microsoft-Windows-WindowsUpdateClient/Operational"&gt;&lt;Select Path="Microsoft-Windows-WindowsUpdateClient/Operational"&gt;*[System[(EventID=19 or EventID=20 or EventID=43)]]&lt;/Select&gt;&lt;/Query&gt;&lt;/QueryList&gt;</Subscription>
    </EventTrigger>
  </Triggers>
  <Principals>
    <Principal id="Author">
      <UserId>S-1-5-18</UserId>
      <RunLevel>HighestAvailable</RunLevel>
    </Principal>
  </Principals>
  <Settings>
    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <AllowHardTerminate>true</AllowHardTerminate>
    <StartWhenAvailable>true</StartWhenAvailable>
    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>
    <IdleSettings>
      <StopOnIdleEnd>false</StopOnIdleEnd>
      <RestartOnIdle>false</RestartOnIdle>
    </IdleSettings>
    <AllowStartOnDemand>true</AllowStartOnDemand>
    <Enabled>true</Enabled>
    <Hidden>false</Hidden>
    <RunOnlyIfIdle>false</RunOnlyIfIdle>
    <DisallowStartOnRemoteAppSession>false</DisallowStartOnRemoteAppSession>
    <UseUnifiedSchedulingEngine>true</UseUnifiedSchedulingEngine>
    <WakeToRun>false</WakeToRun>
    <ExecutionTimeLimit>PT5M</ExecutionTimeLimit>
    <Priority>4</Priority>
  </Settings>
  <Actions Context="Author">
    <Exec>
      <Command>C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe</Command>
      <Arguments>-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "C:\Windows\System32\AsiWinBootGuard.ps1"$argSuffix</Arguments>
    </Exec>
  </Actions>
</Task>
"@
}

function Apply-SystemHiveHardening(
    [string]$SystemRootRegPath,
    [bool]$IsOffline,
    [string]$ProfileName,
    [bool]$IsWhqlSigned,
    [bool]$IsVaultVerified
) {
    $controlSets = @()
    if ($IsOffline) {
        if (-not $WhatIfPreference -and (Test-Path -LiteralPath $SystemRootRegPath)) {
            $children = @(Get-ChildItem -LiteralPath $SystemRootRegPath -ErrorAction SilentlyContinue)
            foreach ($child in $children) {
                $childName = $child.PSChildName
                if ($child -is [System.IDisposable]) { $child.Dispose() }
                if ($childName -match '^ControlSet\d{3}$') {
                    $controlSets += $childName
                }
            }
        }
        if ($controlSets.Count -eq 0) {
            $controlSets = @("ControlSet001")
        }
    } else {
        $controlSets = @("CurrentControlSet")
    }

    foreach ($cs in $controlSets) {
        $dg = "$SystemRootRegPath\$cs\Control\DeviceGuard"
        $hvci = "$dg\Scenarios\HypervisorEnforcedCodeIntegrity"
        $cg = "$dg\Scenarios\CredentialGuard"
        $kss = "$dg\Scenarios\KernelShadowStacks"
        $sg = "$dg\Scenarios\SystemGuard"
        $lsa = "$SystemRootRegPath\$cs\Control\Lsa"
        $bitlocker = "$SystemRootRegPath\$cs\Control\BitLocker"

        if ($ProfileName -eq "GamingThinEL2") {
            Write-GuardStep "Profile=GamingThinEL2: disabling VBS/HVCI under $cs\Control\DeviceGuard..."
            Set-RegDword -Path $dg   -Name "EnableVirtualizationBasedSecurity" -Value 0
            Set-RegDword -Path $dg   -Name "RequirePlatformSecurityFeatures"   -Value 0
            Set-RegDword -Path $dg   -Name "Locked"                            -Value 0
            Set-RegDword -Path $hvci -Name "Enabled"                           -Value 0
            Set-RegDword -Path $hvci -Name "Locked"                            -Value 0
            Set-RegDword -Path $hvci -Name "WasEnabledBy"                      -Value 0
            Set-RegDword -Path $cg   -Name "Enabled"                           -Value 0
            Set-RegDword -Path $kss  -Name "Enabled"                           -Value 0
            Set-RegDword -Path $sg   -Name "Enabled"                           -Value 0
            Set-RegDword -Path $lsa  -Name "LsaCfgFlags"                       -Value 0
        } else {
            if ($IsWhqlSigned) {
                Write-GuardStep "Profile=SecurityDevNV2 (WHQL): enabling VBS/HVCI readiness under $cs\Control\DeviceGuard..."
                Set-RegDword -Path $dg   -Name "EnableVirtualizationBasedSecurity" -Value 1
                Set-RegDword -Path $dg   -Name "Locked"                            -Value 0
                Set-RegDword -Path $hvci -Name "Enabled"                           -Value 1
                Set-RegDword -Path $hvci -Name "Locked"                            -Value 0
            } else {
                Write-Warning "SecurityDevNV2 without -WhqlSigned: keeping HVCI=0 under $cs\Control\DeviceGuard to prevent 0x7B BSOD on test-signed AppleAns.sys."
                Write-GuardLogLine "WARNING: SecurityDevNV2 without -WhqlSigned -- keeping HVCI=0 under $cs to prevent 0x7B BSOD on test-signed AppleAns.sys."
                Set-RegDword -Path $dg   -Name "EnableVirtualizationBasedSecurity" -Value 0
                Set-RegDword -Path $dg   -Name "Locked"                            -Value 0
                Set-RegDword -Path $hvci -Name "Enabled"                           -Value 0
                Set-RegDword -Path $hvci -Name "Locked"                            -Value 0
                Set-RegDword -Path $hvci -Name "WasEnabledBy"                      -Value 0
            }
        }

        # BitLocker Safe Default: PreventDeviceEncryption=1 unless ASIWIN_EL2_VAULT is verified
        if ($IsVaultVerified) {
            Write-GuardStep "ASIWIN_EL2_VAULT verified: allowing BitLocker Device Encryption ($cs\Control\BitLocker\PreventDeviceEncryption=0)..."
            Set-RegDword -Path $bitlocker -Name "PreventDeviceEncryption" -Value 0
        } else {
            Write-GuardStep "BitLocker safe default: setting $cs\Control\BitLocker\PreventDeviceEncryption=1 (no verified ASIWIN_EL2_VAULT)..."
            Set-RegDword -Path $bitlocker -Name "PreventDeviceEncryption" -Value 1
        }
    }

    Write-GuardStep "Enabling Feature Update compatibility (SYSTEM\Setup\MoSetup & LabConfig)..."
    Set-RegDword -Path "$SystemRootRegPath\Setup\MoSetup"   -Name "AllowUpgradesWithUnsupportedTPMOrCPU" -Value 1
    Set-RegDword -Path "$SystemRootRegPath\Setup\LabConfig" -Name "BypassTPMCheck"                       -Value 1
    Set-RegDword -Path "$SystemRootRegPath\Setup\LabConfig" -Name "BypassCPUCheck"                       -Value 1
    Set-RegDword -Path "$SystemRootRegPath\Setup\LabConfig" -Name "BypassSecureBootCheck"                -Value 1
    Set-RegDword -Path "$SystemRootRegPath\Setup\LabConfig" -Name "BypassRAMCheck"                       -Value 1
}

function Apply-SoftwareHiveHardening(
    [string]$SoftwareRootRegPath,
    [bool]$IsOffline,
    [string]$ProfileName,
    [bool]$IsWhqlSigned,
    [bool]$IsVaultVerified
) {
    $spec = Get-AsiWinProfileSpec -ProfileName $ProfileName -IsWhqlSigned $IsWhqlSigned
    Write-GuardStep "Applying SOFTWARE DeviceGuard policies & AsiWin BootGuard metadata (Profile=$($spec.BootProfile), EnforceHypervisorOff=$($spec.EnforceHypervisorOff))..."

    $polDg = "$SoftwareRootRegPath\Policies\Microsoft\Windows\DeviceGuard"
    if ($ProfileName -eq "GamingThinEL2") {
        Set-RegDword -Path $polDg -Name "EnableVirtualizationBasedSecurity" -Value 0
        Set-RegDword -Path $polDg -Name "HypervisorEnforcedCodeIntegrity"   -Value 0
        Set-RegDword -Path $polDg -Name "LsaCfgFlags"                       -Value 0
        Set-RegDword -Path $polDg -Name "HVCIMATRequired"                   -Value 0
    } elseif ($IsWhqlSigned) {
        # Clear forced-off policy overrides so native VBS/HVCI can operate under FEAT_NV2
        Remove-RegValueIfPresent -Path $polDg -Name "EnableVirtualizationBasedSecurity"
        Remove-RegValueIfPresent -Path $polDg -Name "HypervisorEnforcedCodeIntegrity"
        Remove-RegValueIfPresent -Path $polDg -Name "LsaCfgFlags"
        Remove-RegValueIfPresent -Path $polDg -Name "HVCIMATRequired"
    } else {
        # SecurityDevNV2 without WHQL: allow Hyper-V/WSL2 but keep HVCI policy off for test-signed AppleAns.sys
        Remove-RegValueIfPresent -Path $polDg -Name "EnableVirtualizationBasedSecurity"
        Set-RegDword -Path $polDg -Name "HypervisorEnforcedCodeIntegrity" -Value 0
        Set-RegDword -Path $polDg -Name "HVCIMATRequired"                 -Value 0
    }

    $guardMeta = "$SoftwareRootRegPath\AsiWin\BootGuard"
    Set-RegString -Path $guardMeta -Name "BootProfile"          -Value $spec.BootProfile
    Set-RegString -Path $guardMeta -Name "BootProfileSlug"      -Value $spec.Slug
    Set-RegString -Path $guardMeta -Name "WinFlags"             -Value $spec.WinFlags
    Set-RegDword  -Path $guardMeta -Name "WhqlSigned"           -Value ($(if ($IsWhqlSigned) { 1 } else { 0 }))
    Set-RegDword  -Path $guardMeta -Name "EnforceHypervisorOff" -Value ([int]$spec.EnforceHypervisorOff)
    Set-RegDword  -Path $guardMeta -Name "VaultVerified"        -Value ($(if ($IsVaultVerified) { 1 } else { 0 }))
    Set-RegString -Path $guardMeta -Name "RescueBcdAlias"       -Value $script:RescueTag
    Set-RegString -Path $guardMeta -Name "HardenedUtc"          -Value ((Get-Date).ToUniversalTime().ToString("o"))

    if ($IsOffline) {
        # Register \AsiWinBootGuard cleanly on first boot with full output logging to C:\Windows\Logs\AsiWinBootGuard.log
        $runOnce = "$SoftwareRootRegPath\Microsoft\Windows\CurrentVersion\RunOnce"
        $whqlArg = if ($IsWhqlSigned) { " -WhqlSigned" } else { "" }
        $regCmd = 'cmd.exe /c "if not exist C:\Windows\Logs mkdir C:\Windows\Logs & schtasks.exe /Create /TN \AsiWinBootGuard /XML C:\Windows\System32\AsiWinBootGuardTask.xml /F >> C:\Windows\Logs\AsiWinBootGuard.log 2>&1 & powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File C:\Windows\System32\AsiWinBootGuard.ps1 -BootProfile ' + $spec.BootProfile + $whqlArg + ' >> C:\Windows\Logs\AsiWinBootGuard.log 2>&1"'
        Set-RegString -Path $runOnce -Name "AsiWinBootGuardRegister" -Value $regCmd
    }
}

function Apply-BcdHardening([string]$StorePath, [string]$ProfileName, [bool]$IsWhqlSigned, [string]$LogFile = "") {
    $spec = Get-AsiWinProfileSpec -ProfileName $ProfileName -IsWhqlSigned $IsWhqlSigned
    $baseArgs = @()
    $targetIds = @("{current}", "{default}")
    $sourceCopyId = "{current}"

    if ($StorePath) {
        if (-not (Test-Path -LiteralPath $StorePath)) {
            Write-Warning "BCD store not found at '$StorePath' - skipping BCD updates (pass -BcdStore to specify ESP BCD)."
            return
        }
        $baseArgs = @("/store", $StorePath)
        $targetIds = @("{default}")
        $sourceCopyId = "{default}"
        Write-GuardStep "Hardening offline BCD store '$StorePath' (Profile=$($spec.BootProfile))..."
    } else {
        Write-GuardStep "Hardening live Windows BCD (Profile=$($spec.BootProfile))..."
    }

    if ($ProfileName -eq "SecurityDevNV2") {
        foreach ($tid in $targetIds) {
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $tid, "hypervisorlaunchtype", "auto")) -LogFile $LogFile | Out-Null
            if ($IsWhqlSigned) {
                Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $tid, "vsmlaunchtype", "auto")) -IgnoreExitCode -LogFile $LogFile | Out-Null
            } else {
                Write-Warning "SecurityDevNV2 without -WhqlSigned: forcing vsmlaunchtype=off on $tid to prevent 0x7B BSOD on test-signed AppleAns.sys."
                Write-GuardLogLine -Line "WARNING: SecurityDevNV2 without -WhqlSigned -- setting vsmlaunchtype=off on $tid." -LogFile $LogFile
                Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $tid, "vsmlaunchtype", "off")) -IgnoreExitCode -LogFile $LogFile | Out-Null
            }
        }
        if ($StorePath -and -not $IsWhqlSigned) {
            [void](Invoke-BcdRegistrySweepOffline -StorePath $StorePath -SweepHypervisor $false -SweepVsm $true -LogFile $LogFile)
        }
        # Guarantee fallback rescue BCD entry {asiwin-thin-el2} exists and stays hypervisorlaunchtype=off
        [void](Ensure-ThinEl2RescueBcdEntry -StorePath $StorePath -SourceEntryId $sourceCopyId -IsWhqlSigned $IsWhqlSigned -CreateIfMissing $true -LogFile $LogFile)
    } else {
        foreach ($tid in $targetIds) {
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $tid, "hypervisorlaunchtype", "off")) -LogFile $LogFile | Out-Null
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $tid, "vsmlaunchtype", "off")) -IgnoreExitCode -LogFile $LogFile | Out-Null
        }
        if ($StorePath) {
            $swept = Invoke-BcdRegistrySweepOffline -StorePath $StorePath -SweepHypervisor $true -SweepVsm $true -LogFile $LogFile
            Write-GuardStep "Offline BCD registry sweep (250000f0/250000f4) repaired $swept entry(s)."
        }
        # Also keep existing {asiwin-thin-el2} rescue entry locked if present
        [void](Ensure-ThinEl2RescueBcdEntry -StorePath $StorePath -SourceEntryId $sourceCopyId -IsWhqlSigned $IsWhqlSigned -CreateIfMissing $false -LogFile $LogFile)
    }

    if ($IsWhqlSigned) {
        Write-GuardStep "WHQL mode enabled: setting testsigning=off and nointegritychecks=off (anti-cheat compatible)."
        foreach ($tid in $targetIds) {
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $tid, "testsigning", "off")) -LogFile $LogFile | Out-Null
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $tid, "nointegritychecks", "off")) -IgnoreExitCode -LogFile $LogFile | Out-Null
        }
    } else {
        Write-GuardStep "Test-signed Tier-B mode: preserving testsigning=on and nointegritychecks=on."
        foreach ($tid in $targetIds) {
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $tid, "testsigning", "on")) -LogFile $LogFile | Out-Null
            Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $tid, "nointegritychecks", "on")) -IgnoreExitCode -LogFile $LogFile | Out-Null
        }
    }
}

function Stage-BootGuardFiles([string]$WindowsDir, [bool]$IsOffline, [string]$ProfileName, [bool]$IsWhqlSigned) {
    $sys32 = Join-Path $WindowsDir "System32"
    $guardScriptPath = Join-Path $sys32 "AsiWinBootGuard.ps1"
    $taskXmlPath = Join-Path $sys32 "AsiWinBootGuardTask.xml"

    $scriptBody = Get-BootGuardScriptContent -DefaultProfile $ProfileName -IsWhqlSigned $IsWhqlSigned
    $xmlBody = Get-BootGuardTaskXml -ProfileName $ProfileName -IsWhqlSigned $IsWhqlSigned

    Write-GuardStep "Writing Boot Guard script -> $guardScriptPath"
    Write-GuardStep "Writing Scheduled Task XML -> $taskXmlPath"
    if (-not $WhatIfPreference) {
        New-Item -ItemType Directory -Path $sys32 -Force | Out-Null
        Set-Content -Path $guardScriptPath -Value $scriptBody -Encoding UTF8
        Set-Content -Path $taskXmlPath -Value $xmlBody -Encoding Unicode
    }

    if ($IsOffline) {
        # Idempotently hook Windows\Setup\Scripts\SetupComplete.cmd with clean logging to C:\Windows\Logs\AsiWinBootGuard.log
        $setupScriptsDir = Join-Path $WindowsDir "Setup\Scripts"
        $setupComplete = Join-Path $setupScriptsDir "SetupComplete.cmd"
        $markerStart = "REM === AsiWinBootGuard START ==="
        $markerEnd = "REM === AsiWinBootGuard END ==="
        $whqlArg = if ($IsWhqlSigned) { " -WhqlSigned" } else { "" }
        $snippet = @"

$markerStart
if not exist "C:\Windows\Logs" mkdir "C:\Windows\Logs"
echo [%DATE% %TIME%] SetupComplete: registering \AsiWinBootGuard ($ProfileName) >> "C:\Windows\Logs\AsiWinBootGuard.log"
schtasks.exe /Create /TN "\AsiWinBootGuard" /XML "C:\Windows\System32\AsiWinBootGuardTask.xml" /F >> "C:\Windows\Logs\AsiWinBootGuard.log" 2>&1
echo [%DATE% %TIME%] SetupComplete: schtasks exit=%ERRORLEVEL% >> "C:\Windows\Logs\AsiWinBootGuard.log"
powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "C:\Windows\System32\AsiWinBootGuard.ps1" -BootProfile $ProfileName$whqlArg >> "C:\Windows\Logs\AsiWinBootGuard.log" 2>&1
echo [%DATE% %TIME%] SetupComplete: AsiWinBootGuard.ps1 exit=%ERRORLEVEL% >> "C:\Windows\Logs\AsiWinBootGuard.log"
$markerEnd
"@
        Write-GuardStep "Wiring offline first-boot Task Scheduler registration -> $setupComplete"
        if (-not $WhatIfPreference) {
            New-Item -ItemType Directory -Path $setupScriptsDir -Force | Out-Null
            if (Test-Path -LiteralPath $setupComplete) {
                $existing = Get-Content -LiteralPath $setupComplete -Raw
                if ($existing -like "*$markerStart*" -and $existing -like "*$markerEnd*") {
                    $updated = [regex]::Replace(
                        $existing,
                        [regex]::Escape($markerStart) + ".*?" + [regex]::Escape($markerEnd),
                        ($snippet.Trim()),
                        [System.Text.RegularExpressions.RegexOptions]::Singleline
                    )
                    Set-Content -LiteralPath $setupComplete -Value $updated -Encoding ASCII
                } elseif ($existing -notlike "*AsiWinBootGuard*") {
                    Add-Content -LiteralPath $setupComplete -Value $snippet -Encoding ASCII
                }
            } else {
                Set-Content -LiteralPath $setupComplete -Value ("@echo off" + $snippet) -Encoding ASCII
            }
        }
    } else {
        Write-GuardStep "Registering Windows Scheduled Task \AsiWinBootGuard (logging -> $($script:OnlineLogPath))..."
        Write-GuardLogLine "Registering \AsiWinBootGuard task (BootProfile=$ProfileName, WhqlSigned=$IsWhqlSigned)"
        Invoke-GuardCmd "schtasks.exe" @("/Create", "/TN", "\AsiWinBootGuard", "/XML", $taskXmlPath, "/F") -LogFile $script:OnlineLogPath | Out-Null

        Write-GuardStep "Running immediate verification pass of AsiWinBootGuard.ps1..."
        $runArgs = @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", $guardScriptPath, "-BootProfile", $ProfileName)
        if ($IsWhqlSigned) {
            $runArgs += "-WhqlSigned"
        }
        Invoke-GuardCmd "powershell.exe" $runArgs -LogFile $script:OnlineLogPath | Out-Null
    }
}

# ===========================================================================
# Main Entrypoint
# ===========================================================================
$isWhql = [bool]$WhqlSigned
$isVaultVerified = [bool]$VaultVerified

if ($PSCmdlet.ParameterSetName -eq "Offline") {
    $root = Normalize-RootPath $OfflineRoot
    $winDir = Join-Path $root "Windows"
    $sysHive = Join-Path $winDir "System32\config\SYSTEM"
    $swHive = Join-Path $winDir "System32\config\SOFTWARE"

    Write-GuardStep "Mode=OFFLINE OfflineRoot=$root BootProfile=$BootProfile WhqlSigned=$isWhql VaultVerified=$isVaultVerified"
    if (-not (Test-Path -LiteralPath $sysHive)) {
        throw "Offline SYSTEM hive not found at '$sysHive'"
    }
    if (-not (Test-Path -LiteralPath $swHive)) {
        throw "Offline SOFTWARE hive not found at '$swHive'"
    }

    # 1. Offline SYSTEM hive (pre-clean any stale mount, guaranteed retry unload in finally)
    $sysKey = "HKLM\ASIWIN_GUARD_SYS"
    if (-not $WhatIfPreference -and (Test-Path -LiteralPath "Registry::$sysKey")) {
        Invoke-UnloadOfflineHive -HiveKey $sysKey
    }
    $sysLoaded = $false
    try {
        Invoke-GuardCmd "reg.exe" @("load", $sysKey, $sysHive) | Out-Null
        $sysLoaded = (-not $WhatIfPreference)
        Apply-SystemHiveHardening -SystemRootRegPath "Registry::$sysKey" -IsOffline $true -ProfileName $BootProfile -IsWhqlSigned $isWhql -IsVaultVerified $isVaultVerified
    } finally {
        if ($sysLoaded) {
            Invoke-UnloadOfflineHive -HiveKey $sysKey
        }
    }

    # 2. Offline SOFTWARE hive (pre-clean any stale mount, guaranteed retry unload in finally)
    $swKey = "HKLM\ASIWIN_GUARD_SW"
    if (-not $WhatIfPreference -and (Test-Path -LiteralPath "Registry::$swKey")) {
        Invoke-UnloadOfflineHive -HiveKey $swKey
    }
    $swLoaded = $false
    try {
        Invoke-GuardCmd "reg.exe" @("load", $swKey, $swHive) | Out-Null
        $swLoaded = (-not $WhatIfPreference)
        Apply-SoftwareHiveHardening -SoftwareRootRegPath "Registry::$swKey" -IsOffline $true -ProfileName $BootProfile -IsWhqlSigned $isWhql -IsVaultVerified $isVaultVerified
    } finally {
        if ($swLoaded) {
            Invoke-UnloadOfflineHive -HiveKey $swKey
        }
    }

    # 3. Stage BootGuard script + XML + SetupComplete.cmd
    Stage-BootGuardFiles -WindowsDir $winDir -IsOffline $true -ProfileName $BootProfile -IsWhqlSigned $isWhql

    # 4. Offline ESP BCD (if provided or co-located)
    if (-not $SkipBcd) {
        $resolvedBcd = $BcdStore
        if (-not $resolvedBcd) {
            $candidate = Join-Path $root "EFI\Microsoft\Boot\BCD"
            if (Test-Path -LiteralPath $candidate) {
                $resolvedBcd = $candidate
            }
        }
        if ($resolvedBcd) {
            Apply-BcdHardening -StorePath $resolvedBcd -ProfileName $BootProfile -IsWhqlSigned $isWhql
        } else {
            Write-GuardStep "No co-located BCD under $root; pass -BcdStore <ESP>:\EFI\Microsoft\Boot\BCD if ESP is mounted separately."
        }
    }

    Write-GuardStep "Offline Windows Update hardening & Boot Guard staging COMPLETE (Profile=$BootProfile)."
} else {
    # Respect previously verified ASIWIN_EL2_VAULT flag in online mode if caller did not pass -VaultVerified
    if (-not $PSBoundParameters.ContainsKey("VaultVerified")) {
        try {
            $regVault = (Get-ItemProperty -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -Name "VaultVerified" -ErrorAction SilentlyContinue).VaultVerified
            if ($null -ne $regVault -and [int]$regVault -ne 0) {
                $isVaultVerified = $true
            }
        } catch {}
    }

    Write-GuardStep "Mode=ONLINE BootProfile=$BootProfile WhqlSigned=$isWhql VaultVerified=$isVaultVerified"
    $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator
    )
    if (-not $isAdmin -and -not $WhatIfPreference) {
        throw "Online mode requires an elevated Administrator PowerShell session."
    }

    Write-GuardLogLine "=== harden_windows_update.ps1 ONLINE start: BootProfile=$BootProfile WhqlSigned=$isWhql VaultVerified=$isVaultVerified ==="

    # 1. Live SYSTEM & SOFTWARE registry hardening
    Apply-SystemHiveHardening -SystemRootRegPath "HKLM:\SYSTEM" -IsOffline $false -ProfileName $BootProfile -IsWhqlSigned $isWhql -IsVaultVerified $isVaultVerified
    Apply-SoftwareHiveHardening -SoftwareRootRegPath "HKLM:\SOFTWARE" -IsOffline $false -ProfileName $BootProfile -IsWhqlSigned $isWhql -IsVaultVerified $isVaultVerified

    # 2. Live BCD hardening
    if (-not $SkipBcd) {
        Apply-BcdHardening -StorePath "" -ProfileName $BootProfile -IsWhqlSigned $isWhql -LogFile $script:OnlineLogPath
    }

    # 3. Install BootGuard script + register Scheduled Task \AsiWinBootGuard
    Stage-BootGuardFiles -WindowsDir $env:SystemRoot -IsOffline $false -ProfileName $BootProfile -IsWhqlSigned $isWhql

    Write-GuardLogLine "=== harden_windows_update.ps1 ONLINE complete (BootProfile=$BootProfile) ==="
    Write-GuardStep "Online Windows Update hardening & \AsiWinBootGuard Scheduled Task COMPLETE (Profile=$BootProfile)."
}
