<#
.SYNOPSIS
    Registers the Apple AGX Vulkan 1.3 ICD (AppleAgxVkIcd.dll or Mesa Honeykrisp
    vulkan_asahi.dll) with the Windows 11 ARM64 Khronos Vulkan Loader and stages
    DXVK (DX9/10/11) + vkd3d-proton (DX12) DLLs for CS:GO / CS2 and Steam games.

.EXAMPLE
    # Register AppleAgxVkIcd.dll from build output:
    .\install_vulkan_dxvk.ps1 -IcdDir C:\AppleAgxVk

.EXAMPLE
    # Register full Mesa Honeykrisp vulkan_asahi.dll and stage DXVK + vkd3d-proton for CS2:
    .\install_vulkan_dxvk.ps1 -IcdDir C:\AppleAgxVk -UseHoneykrisp `
        -DxvkDir C:\Staging\dxvk-arm64ec `
        -Vkd3dDir C:\Staging\vkd3d-proton-arm64ec `
        -GameDir "C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive\game\bin\win64"
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $false)]
    [string]$IcdDir = "C:\AppleAgxVk",

    [Parameter(Mandatory = $false)]
    [string]$BuildOutputDir = "",

    [Parameter(Mandatory = $false)]
    [switch]$UseHoneykrisp,

    [Parameter(Mandatory = $false)]
    [string]$DxvkDir = "",

    [Parameter(Mandatory = $false)]
    [string]$DxvkArchive = "",

    [Parameter(Mandatory = $false)]
    [string]$Vkd3dDir = "",

    [Parameter(Mandatory = $false)]
    [string]$Vkd3dArchive = "",

    [Parameter(Mandatory = $false)]
    [string]$GameDir = "",

    [Parameter(Mandatory = $false)]
    [string]$ExpectedSha256 = "",

    [Parameter(Mandatory = $false)]
    [switch]$WriteDxvkConfig,

    [Parameter(Mandatory = $false)]
    [switch]$AllowMissingDll,

    [Parameter(Mandatory = $false)]
    [switch]$Uninstall
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$VulkanRegPath  = "HKLM:\SOFTWARE\Khronos\Vulkan\Drivers"
$ManifestName   = if ($UseHoneykrisp) { "vulkan_asahi.json" } else { "apple_agx_icd.json" }
$DllName        = if ($UseHoneykrisp) { "vulkan_asahi.dll" }  else { "AppleAgxVkIcd.dll" }
$ManifestPath   = Join-Path $IcdDir $ManifestName
$TargetDllPath  = Join-Path $IcdDir $DllName
$BackupFilePath = Join-Path $IcdDir "vulkan_drivers_backup.json"

function Assert-Administrator {
    $identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw "Administrator privileges are required to modify $VulkanRegPath. Re-run from an elevated PowerShell prompt."
    }
}

function Write-Utf8NoBomFile {
    param(
        [string]$Path,
        [string]$Content
    )
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($Path, $Content, $utf8NoBom)
}

function Backup-VulkanDriversRegistry {
    param(
        [string]$RegPath,
        [string]$OutFile,
        [string]$TargetValueName
    )
    $keyExisted = Test-Path $RegPath
    $entries = @{}
    $hadPriorTarget = $false
    $priorTargetValue = $null

    if ($keyExisted) {
        $item = Get-ItemProperty -Path $RegPath -ErrorAction Stop
        foreach ($prop in $item.PSObject.Properties) {
            if ($prop.Name -in @("PSPath", "PSParentPath", "PSChildName", "PSDrive", "PSProvider")) {
                continue
            }
            $entries[$prop.Name] = $prop.Value
            if ($prop.Name -eq $TargetValueName) {
                $hadPriorTarget = $true
                $priorTargetValue = $prop.Value
            }
        }
    }

    $backupObj = @{
        timestamp_utc      = (Get-Date).ToUniversalTime().ToString("o")
        registry_path      = $RegPath
        key_existed        = $keyExisted
        target_value_name  = $TargetValueName
        had_prior_target   = $hadPriorTarget
        prior_target_value = $priorTargetValue
        existing_entries   = $entries
    }
    $backupJson = $backupObj | ConvertTo-Json -Depth 5
    Write-Utf8NoBomFile -Path $OutFile -Content $backupJson
    Write-Host "[AppleAgxVk] Backed up Vulkan registry state -> $OutFile ($($entries.Count) existing entries)" -ForegroundColor Cyan
}

function Verify-FileSha256 {
    param(
        [string]$FilePath,
        [string]$ExpectedHash,
        [string]$Label
    )
    if (-not (Test-Path -LiteralPath $FilePath -PathType Leaf)) {
        throw "[$Label] File not found: $FilePath"
    }
    $hashObj = Get-FileHash -LiteralPath $FilePath -Algorithm SHA256
    $actual = $hashObj.Hash.ToUpperInvariant()
    Write-Host "[$Label] SHA-256 ($FilePath): $actual" -ForegroundColor DarkCyan
    if ($ExpectedHash -ne "") {
        $normExpected = $ExpectedHash.Trim().ToUpperInvariant()
        if ($normExpected -notmatch '^[0-9A-F]{64}$') {
            throw "[$Label] Invalid -ExpectedSha256 format (expected 64 hex chars): $ExpectedHash"
        }
        if ($actual -ne $normExpected) {
            throw "[$Label] SHA-256 mismatch for $FilePath! Expected=$normExpected Actual=$actual"
        }
        Write-Host "[$Label] SHA-256 verified OK." -ForegroundColor Green
    }
    return $actual
}

function Expand-BridgeArchive {
    param(
        [string]$ArchivePath,
        [string]$ExtractRoot
    )
    if (-not (Test-Path -LiteralPath $ArchivePath -PathType Leaf)) {
        throw "Archive not found: $ArchivePath"
    }
    New-Item -ItemType Directory -Force -Path $ExtractRoot | Out-Null
    if ($ArchivePath -match '\.zip$') {
        Expand-Archive -Path $ArchivePath -DestinationPath $ExtractRoot -Force
    } else {
        $tarCmd = Get-Command "tar.exe" -ErrorAction SilentlyContinue
        if ($null -eq $tarCmd) {
            throw "tar.exe not found in PATH; cannot extract $ArchivePath"
        }
        # Windows 11 includes bsdtar (supports .tar.gz, .tar.xz, .tar.zst)
        & $tarCmd.Source -xf $ArchivePath -C $ExtractRoot
        if ($LASTEXITCODE -ne 0) {
            throw "tar.exe failed to extract $ArchivePath (exit $LASTEXITCODE)"
        }
    }
    return $ExtractRoot
}

function Copy-RequiredDlls {
    param(
        [string]$SearchRoot,
        [string]$TargetDir,
        [string[]]$DllNames,
        [string]$ComponentLabel
    )
    if (-not (Test-Path -LiteralPath $SearchRoot -PathType Container)) {
        throw "[$ComponentLabel] Search directory does not exist: $SearchRoot"
    }
    New-Item -ItemType Directory -Force -Path $TargetDir | Out-Null
    foreach ($dll in $DllNames) {
        # Prefer arm64ec/arm64 then x64 subdirectories (64-bit games such as CS2 & modern Steam titles)
        $matches = @(Get-ChildItem -Path $SearchRoot -Recurse -Filter $dll -File -ErrorAction SilentlyContinue |
            Sort-Object {
                if ($_.FullName -match 'arm64ec|arm64') { 0 }
                elseif ($_.FullName -match 'x64')       { 1 }
                else                                    { 2 }
            })
        if ($matches.Count -eq 0) {
            Write-Warning "[$ComponentLabel] Could not find $dll under $SearchRoot"
            continue
        }
        $src = $matches[0].FullName
        $dst = Join-Path $TargetDir $dll
        Copy-Item -LiteralPath $src -Destination $dst -Force
        $hash = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash
        Write-Host "[$ComponentLabel] Staged $dll -> $dst (SHA-256: $hash)" -ForegroundColor Green
    }
}

Assert-Administrator

if ($Uninstall) {
    Write-Host "[AppleAgxVk] Uninstalling / rolling back $ManifestPath in $VulkanRegPath..." -ForegroundColor Yellow
    $restoredFromBackup = $false
    if (Test-Path -LiteralPath $BackupFilePath -PathType Leaf) {
        try {
            $backup = Get-Content -LiteralPath $BackupFilePath -Raw | ConvertFrom-Json
            if ($backup.target_value_name -eq $ManifestPath) {
                if ($backup.had_prior_target -and (Test-Path $VulkanRegPath)) {
                    New-ItemProperty -Path $VulkanRegPath -Name $ManifestPath -Value ([int]$backup.prior_target_value) -PropertyType DWord -Force | Out-Null
                    Write-Host "[AppleAgxVk] Restored previous DWORD=$($backup.prior_target_value) for $ManifestPath." -ForegroundColor Green
                    $restoredFromBackup = $true
                }
            }
        } catch {
            Write-Warning "[AppleAgxVk] Could not parse backup file $BackupFilePath ($_); falling back to direct removal."
        }
    }
    if (-not $restoredFromBackup -and (Test-Path $VulkanRegPath)) {
        Remove-ItemProperty -Path $VulkanRegPath -Name $ManifestPath -ErrorAction SilentlyContinue
        Write-Host "[AppleAgxVk] Removed $ManifestPath from $VulkanRegPath." -ForegroundColor Green
    }
    Write-Host "[AppleAgxVk] Rollback complete." -ForegroundColor Green
    exit 0
}

# 1. Stage & validate ICD DLL + JSON manifest
New-Item -ItemType Directory -Force -Path $IcdDir | Out-Null

if ($BuildOutputDir -ne "") {
    if (-not (Test-Path -LiteralPath $BuildOutputDir -PathType Container)) {
        throw "[AppleAgxVk] BuildOutputDir does not exist: $BuildOutputDir"
    }
    $srcDll = Join-Path $BuildOutputDir $DllName
    if (-not (Test-Path -LiteralPath $srcDll -PathType Leaf)) {
        throw "[AppleAgxVk] $srcDll not found in BuildOutputDir."
    }
    Copy-Item -LiteralPath $srcDll -Destination $TargetDllPath -Force
    Write-Host "[AppleAgxVk] Copied $DllName -> $TargetDllPath" -ForegroundColor Green
}

if (Test-Path -LiteralPath $TargetDllPath -PathType Leaf) {
    [void](Verify-FileSha256 -FilePath $TargetDllPath -ExpectedHash $ExpectedSha256 -Label "AppleAgxVk")
} elseif (-not $AllowMissingDll) {
    throw "[AppleAgxVk] Refusing to register missing ICD DLL: $TargetDllPath (pass -BuildOutputDir or -AllowMissingDll to override)."
} else {
    Write-Warning "[AppleAgxVk] Proceeding with missing DLL (-AllowMissingDll): $TargetDllPath"
}

$ManifestObj = @{
    file_format_version = "1.0.1"
    ICD = @{
        library_path          = $TargetDllPath
        api_version           = if ($UseHoneykrisp) { "1.4.303" } else { "1.3.295" }
        is_portability_driver = $false
    }
}
$ManifestJson = $ManifestObj | ConvertTo-Json -Depth 4
Write-Utf8NoBomFile -Path $ManifestPath -Content $ManifestJson
Write-Host "[AppleAgxVk] Wrote Khronos ICD manifest: $ManifestPath" -ForegroundColor Cyan

# 2. Backup existing registry state, then register in HKLM\SOFTWARE\Khronos\Vulkan\Drivers (DWORD = 0 enables ICD)
Backup-VulkanDriversRegistry -RegPath $VulkanRegPath -OutFile $BackupFilePath -TargetValueName $ManifestPath
if (-not (Test-Path $VulkanRegPath)) {
    New-Item -Path $VulkanRegPath -Force | Out-Null
}
New-ItemProperty -Path $VulkanRegPath -Name $ManifestPath -Value 0 -PropertyType DWord -Force | Out-Null
Write-Host "[AppleAgxVk] Registered ICD in $VulkanRegPath (DWORD=0)" -ForegroundColor Green

# 3 & 4. Stage DXVK (D3D9 / D3D10 / D3D11 / DXGI) and vkd3d-proton (D3D12)
$DxvkDlls    = @("d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll")
$Vkd3dDlls   = @("d3d12.dll", "d3d12core.dll")
$StageTarget = if ($GameDir -ne "") { $GameDir } else { Join-Path $IcdDir "dxvk-vkd3d-staging" }
$TmpDirs     = @()

try {
    if ($DxvkArchive -ne "") {
        $tmpDxvk = Join-Path $IcdDir "_tmp_dxvk"
        $TmpDirs += $tmpDxvk
        $DxvkDir = Expand-BridgeArchive -ArchivePath $DxvkArchive -ExtractRoot $tmpDxvk
    }
    if ($DxvkDir -ne "") {
        Copy-RequiredDlls -SearchRoot $DxvkDir -TargetDir $StageTarget -DllNames $DxvkDlls -ComponentLabel "DXVK"
    }

    if ($Vkd3dArchive -ne "") {
        $tmpVkd3d = Join-Path $IcdDir "_tmp_vkd3d"
        $TmpDirs += $tmpVkd3d
        $Vkd3dDir = Expand-BridgeArchive -ArchivePath $Vkd3dArchive -ExtractRoot $tmpVkd3d
    }
    if ($Vkd3dDir -ne "") {
        Copy-RequiredDlls -SearchRoot $Vkd3dDir -TargetDir $StageTarget -DllNames $Vkd3dDlls -ComponentLabel "vkd3d-proton"
    }
} finally {
    foreach ($tmp in $TmpDirs) {
        if (Test-Path -LiteralPath $tmp) {
            Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

# 5. Write Apple AGX UMA-tuned dxvk.conf (CS:GO / CS2 & Steam recommended defaults)
if ($WriteDxvkConfig -or $GameDir -ne "") {
    $DxvkConfPath = Join-Path $StageTarget "dxvk.conf"
    $DxvkConf = @"
# Apple AGX (M1/M2/M4) Unified Memory DXVK Tuning Profile
# Generated by AppleAgxVk install_vulkan_dxvk.ps1
d3d11.maxFeatureLevel = 12_1
dxvk.enableGraphicsPipelineLibrary = Auto
dxvk.enableStateCache = True
dxvk.zeroMappedMemory = False
# Apple AGX uses 16 KiB UAT pages and zero-copy unified memory:
dxvk.maxChunkSize = 64
# Recommended CS:GO / CS2 launch flags: -vulkan (native) or -dx11 (via DXVK)
"@
    New-Item -ItemType Directory -Force -Path $StageTarget | Out-Null
    Write-Utf8NoBomFile -Path $DxvkConfPath -Content $DxvkConf
    Write-Host "[DXVK] Wrote Apple AGX tuned config: $DxvkConfPath" -ForegroundColor Cyan
}

# 6. Optional vulkaninfo verification
$vkInfo = Get-Command "vulkaninfo.exe" -ErrorAction SilentlyContinue
if ($null -ne $vkInfo) {
    Write-Host "[AppleAgxVk] Running vulkaninfo --summary..." -ForegroundColor Cyan
    & $vkInfo.Source --summary
} else {
    Write-Host "[AppleAgxVk] vulkaninfo.exe not in PATH; install LunarG Vulkan Runtime/SDK to inspect devices." -ForegroundColor Yellow
}

Write-Host "[AppleAgxVk] Installation complete." -ForegroundColor Green
