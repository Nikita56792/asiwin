<#
.SYNOPSIS
    Windows Update Hardening & EL2 Boot Guard for Native Windows 11 ARM64 on Apple Silicon.

.DESCRIPTION
    Protects native Windows 11 ARM64 installations running under the AsiWin EL2
    hypervisor (M1 / M2 / M4 / M4 Max) from Windows Update regressions that could
    enable Hyper-V/VBS/HVCI, block 24H2->25H2->26H2 Feature Updates, or wipe
    required BCD boot settings before a reboot.

    Supports BOTH:
      - Offline servicing (-OfflineRoot <drive>, e.g. W:\ + optional -BcdStore S:\EFI\Microsoft\Boot\BCD)
        Safely loads/unloads offline SYSTEM and SOFTWARE registry hives, hardens ESP BCD,
        installs Windows\System32\AsiWinBootGuard.ps1 + AsiWinBootGuardTask.xml, and hooks
        first-boot Task Scheduler registration (SetupComplete.cmd + RunOnce).
      - Online live Windows 11 execution (-Online)
        Hardens HKLM:\SYSTEM and HKLM:\SOFTWARE directly, configures {current} BCD,
        installs C:\Windows\System32\AsiWinBootGuard.ps1, registers the \AsiWinBootGuard
        Scheduled Task (Startup + Shutdown/Reboot + Windows Update install triggers),
        and runs an immediate verification pass.

    Hardening actions performed:
      1. Disables VBS & HVCI:
           - SYSTEM\CurrentControlSet\Control\DeviceGuard\EnableVirtualizationBasedSecurity = 0
           - SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity\Enabled = 0
           - Plus CredentialGuard/KernelShadowStacks/LsaCfgFlags=0 and SOFTWARE DeviceGuard Policies=0
         so Windows Update never turns on Hyper-V inside our EL2 hypervisor.
      2. Sets SYSTEM\Setup\MoSetup\AllowUpgradesWithUnsupportedTPMOrCPU = 1
         (plus Setup\LabConfig bypass keys) so Feature Updates (24H2->25H2->26H2)
         never block on Apple Silicon CPU/TPM checks.
      3. Installs C:\Windows\System32\AsiWinBootGuard.ps1 and Scheduled Task
         \AsiWinBootGuard triggered at System Startup, Shutdown/Reboot (System Event 1074/109),
         and Windows Update completion (WindowsUpdateClient Event 19/43).
         Guarantees:
           - bcdedit /set {current} hypervisorlaunchtype off
           - Preserves testsigning on ONLY when -WhqlSigned is NOT set
             (pass -WhqlSigned once drivers carry Microsoft WHQL/Attestation signatures
              for testsigning=off / native anti-cheat compatibility).

.EXAMPLE
    # Offline hardening against mounted USB/NVMe Windows volume W:\ and ESP S:\
    powershell.exe -ExecutionPolicy Bypass -File .\harden_windows_update.ps1 `
        -OfflineRoot "W:\" `
        -BcdStore "S:\EFI\Microsoft\Boot\BCD"

.EXAMPLE
    # Online hardening inside live Windows 11 ARM64 (Tier-B test-signed drivers)
    powershell.exe -ExecutionPolicy Bypass -File .\harden_windows_update.ps1 -Online

.EXAMPLE
    # Online hardening after upgrading to Microsoft WHQL / Attestation-signed drivers
    powershell.exe -ExecutionPolicy Bypass -File .\harden_windows_update.ps1 -Online -WhqlSigned
#>
[CmdletBinding(DefaultParameterSetName = "Online", SupportsShouldProcess = $true)]
param(
    [Parameter(Mandatory = $true, ParameterSetName = "Offline")]
    [ValidateNotNullOrEmpty()]
    [string]$OfflineRoot,

    [Parameter(Mandatory = $false, ParameterSetName = "Offline")]
    [string]$BcdStore = "",

    [Parameter(Mandatory = $true, ParameterSetName = "Online")]
    [switch]$Online,

    [Parameter(Mandatory = $false)]
    [switch]$WhqlSigned,

    [Parameter(Mandatory = $false)]
    [switch]$SkipBcd
)

$ErrorActionPreference = "Stop"

function Write-GuardStep([string]$Message) {
    Write-Host "[AsiWin-Guard] $Message" -ForegroundColor Cyan
}

function Invoke-GuardCmd([string]$Exe, [string[]]$Arguments, [switch]$IgnoreExitCode) {
    Write-Host "  > $Exe $($Arguments -join ' ')" -ForegroundColor DarkGray
    if ($WhatIfPreference) {
        return 0
    }
    & $Exe @Arguments
    $rc = $LASTEXITCODE
    if (-not $IgnoreExitCode -and $rc -ne 0) {
        throw "Command failed with exit code ${rc}: $Exe $($Arguments -join ' ')"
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

function Get-BootGuardScriptContent([bool]$IsWhqlSigned) {
    $whqlLiteral = if ($IsWhqlSigned) { '$true' } else { '$false' }
    return @"
<#
.SYNOPSIS
    AsiWin EL2 Boot Guard (installed at C:\Windows\System32\AsiWinBootGuard.ps1).
    Triggered at System Startup, Shutdown/Reboot, and Windows Update completion.
    Guarantees hypervisorlaunchtype=off, VBS/HVCI disabled, and MoSetup upgrade
    compatibility so Windows Update can NEVER break boot under the AsiWin EL2 hypervisor.
#>
param(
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

# Allow runtime override from HKLM:\SOFTWARE\AsiWin\BootGuard\WhqlSigned unless caller passed -WhqlSigned explicitly
`$effectiveWhql = [bool]`$WhqlSigned
if (-not `$PSBoundParameters.ContainsKey("WhqlSigned")) {
    try {
        `$regWhql = (Get-ItemProperty -Path "HKLM:\SOFTWARE\AsiWin\BootGuard" -Name "WhqlSigned" -ErrorAction SilentlyContinue).WhqlSigned
        if (`$null -ne `$regWhql) {
            `$effectiveWhql = ([int]`$regWhql -ne 0)
        }
    } catch {}
}

`$bcdedit = Join-Path `$sysRoot "System32\bcdedit.exe"
if (-not (Test-Path -LiteralPath `$bcdedit)) { `$bcdedit = "bcdedit.exe" }

function Invoke-BcdSet([string]`$TargetId, [string]`$Key, [string]`$Val) {
    for (`$try = 0; `$try -lt 2; `$try++) {
        & `$bcdedit /set `$TargetId `$Key `$Val 2>&1 | Out-Null
        if (`$LASTEXITCODE -eq 0) { return 0 }
        Start-Sleep -Milliseconds 150
    }
    return `$LASTEXITCODE
}

# 1. Always keep Windows Hyper-V/VSM off on BOTH {current} and {default} (locale-independent bcdedit keywords)
`$rcHypCur = Invoke-BcdSet "{current}" "hypervisorlaunchtype" "off"
`$rcHypDef = Invoke-BcdSet "{default}" "hypervisorlaunchtype" "off"
[void](Invoke-BcdSet "{current}" "vsmlaunchtype" "off")
[void](Invoke-BcdSet "{default}" "vsmlaunchtype" "off")

# 1b. Locale-independent BCD registry sweep (works identically on English, Russian, Japanese, etc.):
#     Element 250000f0 = BcdOSLoaderInteger_HypervisorLaunchType (0=Off, 1=Auto).
#     Repairs ANY staged Windows Update / Feature Update boot entry (e.g. bootsequence target) too!
`$bcdRepairedCount = 0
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
                    [void](Invoke-BcdSet `$guid "vsmlaunchtype" "off")
                }
            }
        }
    }
} catch {}

# 2. Preserve testsigning ONLY when NOT running WHQL/Attestation-signed drivers
`$testSignAction = "preserved-off (WhqlSigned)"
if (-not `$effectiveWhql) {
    `$rcTs = Invoke-BcdSet "{current}" "testsigning" "on"
    [void](Invoke-BcdSet "{default}" "testsigning" "on")
    `$testSignAction = "enforced-on (rc=`$rcTs)"
}

# 3. Re-assert VBS/HVCI disabled and Feature Update MoSetup bypass in live registry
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
    @{ Path = "HKLM:\SOFTWARE\Policies\Microsoft\Windows\DeviceGuard"; Name = "LsaCfgFlags"; Value = 0 },
    @{ Path = "HKLM:\SYSTEM\Setup\MoSetup"; Name = "AllowUpgradesWithUnsupportedTPMOrCPU"; Value = 1 }
)
foreach (`$rule in `$dwordRules) {
    try {
        if (-not (Test-Path -LiteralPath `$rule.Path)) {
            `$k = New-Item -Path `$rule.Path -Force
            if (`$k -is [System.IDisposable]) { `$k.Dispose() }
        }
        New-ItemProperty -Path `$rule.Path -Name `$rule.Name -Value `$rule.Value -PropertyType DWord -Force | Out-Null
    } catch {}
}

Write-GuardLog "BootGuard pass complete: hypervisorlaunchtype=off (cur=`$rcHypCur, def=`$rcHypDef, swept=`$bcdRepairedCount), testsigning=`$testSignAction, VBS/HVCI=0, MoSetup=1"
exit 0
"@
}

function Get-BootGuardTaskXml([bool]$IsWhqlSigned) {
    $argSuffix = if ($IsWhqlSigned) { " -WhqlSigned" } else { "" }
    return @"
<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.3" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Author>Apple Silicon Windows 11 Project</Author>
    <Description>Guarantees hypervisorlaunchtype=off, VBS/HVCI disabled, MoSetup upgrade compatibility, and appropriate testsigning policy at Startup, Shutdown/Reboot, and Windows Update completion so Windows Update never breaks AsiWin EL2 boot.</Description>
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

function Apply-SystemHiveHardening([string]$SystemRootRegPath, [bool]$IsOffline) {
    # Determine ControlSet subkeys to harden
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

        Write-GuardStep "Disabling VBS/HVCI under $cs\Control\DeviceGuard..."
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
    }

    Write-GuardStep "Enabling Feature Update compatibility (SYSTEM\Setup\MoSetup & LabConfig)..."
    Set-RegDword -Path "$SystemRootRegPath\Setup\MoSetup"   -Name "AllowUpgradesWithUnsupportedTPMOrCPU" -Value 1
    Set-RegDword -Path "$SystemRootRegPath\Setup\LabConfig" -Name "BypassTPMCheck"                       -Value 1
    Set-RegDword -Path "$SystemRootRegPath\Setup\LabConfig" -Name "BypassCPUCheck"                       -Value 1
    Set-RegDword -Path "$SystemRootRegPath\Setup\LabConfig" -Name "BypassSecureBootCheck"                -Value 1
    Set-RegDword -Path "$SystemRootRegPath\Setup\LabConfig" -Name "BypassRAMCheck"                       -Value 1
}

function Apply-SoftwareHiveHardening([string]$SoftwareRootRegPath, [bool]$IsOffline, [bool]$IsWhqlSigned) {
    Write-GuardStep "Applying SOFTWARE DeviceGuard policies & AsiWin BootGuard metadata..."
    $polDg = "$SoftwareRootRegPath\Policies\Microsoft\Windows\DeviceGuard"
    Set-RegDword -Path $polDg -Name "EnableVirtualizationBasedSecurity" -Value 0
    Set-RegDword -Path $polDg -Name "HypervisorEnforcedCodeIntegrity"   -Value 0
    Set-RegDword -Path $polDg -Name "LsaCfgFlags"                       -Value 0
    Set-RegDword -Path $polDg -Name "HVCIMATRequired"                   -Value 0

    $guardMeta = "$SoftwareRootRegPath\AsiWin\BootGuard"
    Set-RegDword  -Path $guardMeta -Name "WhqlSigned"           -Value ($(if ($IsWhqlSigned) { 1 } else { 0 }))
    Set-RegDword  -Path $guardMeta -Name "EnforceHypervisorOff" -Value 1
    Set-RegString -Path $guardMeta -Name "HardenedUtc"          -Value ((Get-Date).ToUniversalTime().ToString("o"))

    if ($IsOffline) {
        # Ensure Task Scheduler imports AsiWinBootGuardTask.xml automatically on first boot
        $runOnce = "$SoftwareRootRegPath\Microsoft\Windows\CurrentVersion\RunOnce"
        $regCmd = 'cmd.exe /c schtasks.exe /Create /TN "\AsiWinBootGuard" /XML "C:\Windows\System32\AsiWinBootGuardTask.xml" /F && powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "C:\Windows\System32\AsiWinBootGuard.ps1"'
        Set-RegString -Path $runOnce -Name "AsiWinBootGuardRegister" -Value $regCmd
    }
}

function Apply-BcdHardening([string]$StorePath, [bool]$IsWhqlSigned) {
    $baseArgs = @()
    $targetId = "{current}"
    if ($StorePath) {
        if (-not (Test-Path -LiteralPath $StorePath)) {
            Write-Warning "BCD store not found at '$StorePath' - skipping BCD updates (pass -BcdStore to specify ESP BCD)."
            return
        }
        $baseArgs = @("/store", $StorePath)
        $targetId = "{default}"
        Write-GuardStep "Hardening offline BCD store '$StorePath' ($targetId)..."
    } else {
        Write-GuardStep "Hardening live Windows BCD ($targetId)..."
    }

    Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $targetId, "hypervisorlaunchtype", "off")) | Out-Null
    Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $targetId, "vsmlaunchtype", "off")) -IgnoreExitCode | Out-Null

    if ($IsWhqlSigned) {
        Write-GuardStep "WHQL mode enabled: setting testsigning=off and nointegritychecks=off (anti-cheat compatible)."
        Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $targetId, "testsigning", "off")) | Out-Null
        Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $targetId, "nointegritychecks", "off")) -IgnoreExitCode | Out-Null
    } else {
        Write-GuardStep "Test-signed Tier-B mode: preserving testsigning=on."
        Invoke-GuardCmd "bcdedit.exe" ($baseArgs + @("/set", $targetId, "testsigning", "on")) | Out-Null
    }
}

function Stage-BootGuardFiles([string]$WindowsDir, [bool]$IsOffline, [bool]$IsWhqlSigned) {
    $sys32 = Join-Path $WindowsDir "System32"
    $guardScriptPath = Join-Path $sys32 "AsiWinBootGuard.ps1"
    $taskXmlPath = Join-Path $sys32 "AsiWinBootGuardTask.xml"

    $scriptBody = Get-BootGuardScriptContent -IsWhqlSigned $IsWhqlSigned
    $xmlBody = Get-BootGuardTaskXml -IsWhqlSigned $IsWhqlSigned

    Write-GuardStep "Writing Boot Guard script -> $guardScriptPath"
    Write-GuardStep "Writing Scheduled Task XML -> $taskXmlPath"
    if (-not $WhatIfPreference) {
        New-Item -ItemType Directory -Path $sys32 -Force | Out-Null
        Set-Content -Path $guardScriptPath -Value $scriptBody -Encoding UTF8
        Set-Content -Path $taskXmlPath -Value $xmlBody -Encoding Unicode
    }

    if ($IsOffline) {
        # Idempotently hook Windows\Setup\Scripts\SetupComplete.cmd for OOBE/first-boot registration
        $setupScriptsDir = Join-Path $WindowsDir "Setup\Scripts"
        $setupComplete = Join-Path $setupScriptsDir "SetupComplete.cmd"
        $marker = "REM === AsiWinBootGuard ==="
        $snippet = @"

$marker
schtasks.exe /Create /TN "\AsiWinBootGuard" /XML "C:\Windows\System32\AsiWinBootGuardTask.xml" /F >nul 2>&1
powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "C:\Windows\System32\AsiWinBootGuard.ps1" >nul 2>&1
"@
        Write-GuardStep "Wiring offline first-boot Task Scheduler registration -> $setupComplete"
        if (-not $WhatIfPreference) {
            New-Item -ItemType Directory -Path $setupScriptsDir -Force | Out-Null
            if (Test-Path -LiteralPath $setupComplete) {
                $existing = Get-Content -LiteralPath $setupComplete -Raw
                if ($existing -notlike "*$marker*") {
                    Add-Content -LiteralPath $setupComplete -Value $snippet -Encoding ASCII
                }
            } else {
                Set-Content -LiteralPath $setupComplete -Value ("@echo off" + $snippet) -Encoding ASCII
            }
        }
    } else {
        Write-GuardStep "Registering Windows Scheduled Task \AsiWinBootGuard..."
        Invoke-GuardCmd "schtasks.exe" @("/Create", "/TN", "\AsiWinBootGuard", "/XML", $taskXmlPath, "/F") | Out-Null

        Write-GuardStep "Running immediate verification pass of AsiWinBootGuard.ps1..."
        $runArgs = @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", $guardScriptPath)
        if ($IsWhqlSigned) {
            $runArgs += "-WhqlSigned"
        }
        Invoke-GuardCmd "powershell.exe" $runArgs | Out-Null
    }
}

# ===========================================================================
# Main Entrypoint
# ===========================================================================
$isWhql = [bool]$WhqlSigned

if ($PSCmdlet.ParameterSetName -eq "Offline") {
    $root = Normalize-RootPath $OfflineRoot
    $winDir = Join-Path $root "Windows"
    $sysHive = Join-Path $winDir "System32\config\SYSTEM"
    $swHive = Join-Path $winDir "System32\config\SOFTWARE"

    Write-GuardStep "Mode=OFFLINE OfflineRoot=$root WhqlSigned=$isWhql"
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
        Apply-SystemHiveHardening -SystemRootRegPath "Registry::$sysKey" -IsOffline $true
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
        Apply-SoftwareHiveHardening -SoftwareRootRegPath "Registry::$swKey" -IsOffline $true -IsWhqlSigned $isWhql
    } finally {
        if ($swLoaded) {
            Invoke-UnloadOfflineHive -HiveKey $swKey
        }
    }

    # 3. Stage BootGuard script + XML + SetupComplete.cmd
    Stage-BootGuardFiles -WindowsDir $winDir -IsOffline $true -IsWhqlSigned $isWhql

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
            Apply-BcdHardening -StorePath $resolvedBcd -IsWhqlSigned $isWhql
        } else {
            Write-GuardStep "No co-located BCD under $root; pass -BcdStore <ESP>:\EFI\Microsoft\Boot\BCD if ESP is mounted separately."
        }
    }

    Write-GuardStep "Offline Windows Update hardening & Boot Guard staging COMPLETE."
} else {
    Write-GuardStep "Mode=ONLINE WhqlSigned=$isWhql"
    $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator
    )
    if (-not $isAdmin -and -not $WhatIfPreference) {
        throw "Online mode requires an elevated Administrator PowerShell session."
    }

    # 1. Live SYSTEM & SOFTWARE registry hardening
    Apply-SystemHiveHardening -SystemRootRegPath "HKLM:\SYSTEM" -IsOffline $false
    Apply-SoftwareHiveHardening -SoftwareRootRegPath "HKLM:\SOFTWARE" -IsOffline $false -IsWhqlSigned $isWhql

    # 2. Live BCD hardening
    if (-not $SkipBcd) {
        Apply-BcdHardening -StorePath "" -IsWhqlSigned $isWhql
    }

    # 3. Install BootGuard script + register Scheduled Task \AsiWinBootGuard
    Stage-BootGuardFiles -WindowsDir $env:SystemRoot -IsOffline $false -IsWhqlSigned $isWhql

    Write-GuardStep "Online Windows Update hardening & \AsiWinBootGuard Scheduled Task COMPLETE."
}
