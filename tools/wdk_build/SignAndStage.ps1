<#
.SYNOPSIS
    Tier B Windows 11 ARM64 WDK 10.0.28000 Driver Build, Catalog, Test-Sign & Stage Script.

.DESCRIPTION
    Designed to run inside the Parallels Windows 11 ARM64 VM (either manually or
    invoked by tools/wdk_build/build_wdk_parallels.py --build).

    Steps:
      1. Locates Visual Studio 2022 MSBuild.exe and Windows Driver Kit (WDK) 10.0.28000 tools
         (inf2cat.exe, signtool.exe).
      2. Builds AsiWinDrivers.sln for Platform=ARM64, Configuration=Release.
      3. Ensures a local SHA-256 test-signing certificate ("AsiWin Test Signing CA") exists
         and exports AsiWinTestCert.cer for bare-metal/VM test-signing trust stores.
      4. Stages each driver's .sys + .inf into <OutDir>\<DriverName>\, runs inf2cat to generate
         the driver catalog (.cat), and test-signs both .sys and .cat with signtool (SHA-256).
      5. Writes <OutDir>\wdk_build_manifest.json summarizing all signed driver packages.

.EXAMPLE
    powershell.exe -ExecutionPolicy Bypass -File .\SignAndStage.ps1 `
        -RepoRoot "C:\AsiWinBuild\repo" `
        -OutDir   "C:\AsiWinBuild\wdk-signed"
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $false)]
    [string]$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path,

    [Parameter(Mandatory = $false)]
    [string]$SolutionPath = (Join-Path $PSScriptRoot "AsiWinDrivers.sln"),

    [Parameter(Mandatory = $false)]
    [string]$Configuration = "Release",

    [Parameter(Mandatory = $false)]
    [string]$Platform = "ARM64",

    [Parameter(Mandatory = $false)]
    [string]$OutDir = (Join-Path $PSScriptRoot "wdk-signed"),

    [Parameter(Mandatory = $false)]
    [string]$CertSubject = "CN=AsiWin Test Signing CA",

    [Parameter(Mandatory = $false)]
    [string]$WdkVersion = "10.0.28000",

    [Parameter(Mandatory = $false)]
    [string[]]$TargetProjects = @(),

    [Parameter(Mandatory = $false)]
    [switch]$BuildAgent,

    [Parameter(Mandatory = $false)]
    [switch]$MergeManifest,

    [Parameter(Mandatory = $false)]
    [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"

function Write-Stage([string]$Message) {
    Write-Host "[AsiWin-WDK] $Message" -ForegroundColor Cyan
}

function Find-MSBuild {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $found = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find "MSBuild\**\Bin\arm64\MSBuild.exe" 2>$null | Select-Object -First 1
        if (-not $found) {
            $found = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find "MSBuild\**\Bin\*\MSBuild.exe" 2>$null | Select-Object -First 1
        }
        if (-not $found) {
            $found = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find "MSBuild\**\Bin\MSBuild.exe" 2>$null | Select-Object -First 1
        }
        if ($found -and (Test-Path $found)) {
            return $found
        }
    }
    $candidates = @(
        "$env:ProgramFiles\Microsoft Visual Studio\2022\Enterprise\MSBuild\Current\Bin\arm64\MSBuild.exe",
        "$env:ProgramFiles\Microsoft Visual Studio\2022\Professional\MSBuild\Current\Bin\arm64\MSBuild.exe",
        "$env:ProgramFiles\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\arm64\MSBuild.exe",
        "$env:ProgramFiles\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\arm64\MSBuild.exe",
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\arm64\MSBuild.exe",
        "$env:ProgramFiles\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\amd64\MSBuild.exe",
        "$env:ProgramFiles\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe",
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe"
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) { return $c }
    }
    $cmd = Get-Command msbuild.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    throw "MSBuild.exe not found. Install Visual Studio 2022 (Desktop development with C++ + ARM64 build tools) and WDK $WdkVersion."
}

function Find-WdkTool([string]$ToolName) {
    $kitsRoot = "${env:ProgramFiles(x86)}\Windows Kits\10\bin"
    if (Test-Path $kitsRoot) {
        # Prefer exact WdkVersion prefix (e.g. 10.0.28000.*), then newest installed kit
        $verDirs = Get-ChildItem -Path $kitsRoot -Directory | Sort-Object Name -Descending
        $preferred = @($verDirs | Where-Object { $_.Name -like "$WdkVersion*" }) + @($verDirs | Where-Object { $_.Name -notlike "$WdkVersion*" })
        foreach ($vd in $preferred) {
            foreach ($arch in @("arm64", "x64", "x86")) {
                $p = Join-Path $vd.FullName "$arch\$ToolName"
                if (Test-Path $p) { return $p }
            }
        }
        # inf2cat frequently lives in Windows Kits\10\bin\x86\inf2cat.exe or <ver>\x86
        foreach ($arch in @("arm64", "x64", "x86")) {
            $p = Join-Path $kitsRoot "$arch\$ToolName"
            if (Test-Path $p) { return $p }
        }
    }
    $cmd = Get-Command $ToolName -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    throw "WDK tool '$ToolName' not found under '$kitsRoot'. Install WDK $WdkVersion."
}

function Ensure-TestCertificate([string]$Subject, [string]$ExportCerPath) {
    $storeLocation = "Cert:\LocalMachine\My"
    try {
        $existing = Get-ChildItem $storeLocation -ErrorAction Stop |
            Where-Object { $_.Subject -eq $Subject -and $_.HasPrivateKey } |
            Sort-Object NotAfter -Descending |
            Select-Object -First 1
    } catch {
        $storeLocation = "Cert:\CurrentUser\My"
        $existing = Get-ChildItem $storeLocation |
            Where-Object { $_.Subject -eq $Subject -and $_.HasPrivateKey } |
            Sort-Object NotAfter -Descending |
            Select-Object -First 1
    }

    if (-not $existing) {
        Write-Stage "Creating self-signed test certificate '$Subject' in $storeLocation"
        $existing = New-SelfSignedCertificate `
            -Type CodeSigningCert `
            -Subject $Subject `
            -KeyUsage DigitalSignature `
            -KeyAlgorithm RSA `
            -KeyLength 2048 `
            -HashAlgorithm SHA256 `
            -CertStoreLocation $storeLocation `
            -NotAfter (Get-Date).AddYears(5)
    } else {
        Write-Stage "Reusing test certificate '$Subject' ($($existing.Thumbprint)) from $storeLocation"
    }

    Export-Certificate -Cert $existing -FilePath $ExportCerPath -Force | Out-Null

    # If elevated, also install into LocalMachine Root + TrustedPublisher so test-signed drivers load immediately
    try {
        $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
            [Security.Principal.WindowsBuiltInRole]::Administrator
        )
        if ($isAdmin) {
            Import-Certificate -FilePath $ExportCerPath -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
            Import-Certificate -FilePath $ExportCerPath -CertStoreLocation "Cert:\LocalMachine\TrustedPublisher" | Out-Null
            Write-Stage "Installed AsiWinTestCert.cer into LocalMachine\Root and LocalMachine\TrustedPublisher"
        }
    } catch {
        Write-Warning "Could not auto-install test certificate into LocalMachine stores: $_"
    }

    return @{
        Thumbprint    = $existing.Thumbprint
        StoreLocation = $storeLocation
        CerPath       = $ExportCerPath
    }
}

function Get-ProjectMeta([string]$VcxprojPath) {
    [xml]$xml = Get-Content -Path $VcxprojPath
    $ns = New-Object System.Xml.XmlNamespaceManager($xml.NameTable)
    $ns.AddNamespace("ms", "http://schemas.microsoft.com/developer/msbuild/2003")
    $targetNode = $xml.SelectSingleNode("//ms:TargetName", $ns)
    if (-not $targetNode) {
        $targetNode = $xml.SelectSingleNode("//ms:RootNamespace", $ns)
    }
    $targetName = if ($targetNode) { $targetNode.InnerText.Trim() } else { [IO.Path]::GetFileNameWithoutExtension($VcxprojPath) }
    $projDir = Split-Path -Parent $VcxprojPath
    $infFiles = Get-ChildItem -Path $projDir -Filter "*.inf" -File
    return @{
        Vcxproj    = $VcxprojPath
        ProjectDir = $projDir
        TargetName = $targetName
        InfFiles   = $infFiles
    }
}

function Find-VcVarsAll {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $installPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.ARM64 -property installationPath 2>$null | Select-Object -First 1
        if (-not $installPath) {
            $installPath = & $vswhere -latest -products * -property installationPath 2>$null | Select-Object -First 1
        }
        if ($installPath) {
            $vc = Join-Path $installPath "VC\Auxiliary\Build\vcvarsall.bat"
            if (Test-Path $vc) { return $vc }
        }
    }
    $candidates = @(
        "$env:ProgramFiles\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat",
        "$env:ProgramFiles\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvarsall.bat",
        "$env:ProgramFiles\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat",
        "$env:ProgramFiles\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat",
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat"
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) { return $c }
    }
    throw "VS2022 vcvarsall.bat not found for ARM64 cl.exe build."
}

function Assert-PeArm64([string]$ExePath) {
    $bytes = [System.IO.File]::ReadAllBytes($ExePath)
    if ($bytes.Length -lt 0x100 -or $bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) {
        throw "Invalid MZ PE image: $ExePath"
    }
    $peOff = [System.BitConverter]::ToInt32($bytes, 0x3C)
    $machine = [System.BitConverter]::ToUInt16($bytes, $peOff + 4)
    if ($machine -ne 0xAA64) {
        throw ("Unexpected PE machine 0x{0:X4} (expected 0xAA64 ARM64) in {1}" -f $machine, $ExePath)
    }
}

Write-Stage "RepoRoot      : $RepoRoot"
Write-Stage "SolutionPath  : $SolutionPath"
Write-Stage "Platform/Cfg  : $Platform / $Configuration"
Write-Stage "OutDir        : $OutDir"
if ($TargetProjects -and $TargetProjects.Count -gt 0) {
    Write-Stage "TargetProjects: $($TargetProjects -join ', ')"
}
if ($BuildAgent) {
    Write-Stage "BuildAgent    : enabled (AsiWinAgent.exe ARM64 cl.exe)"
}

$hasKernelTargets = ($TargetProjects -and $TargetProjects.Count -gt 0) -or (-not $BuildAgent)
if ($hasKernelTargets -and (-not $TargetProjects -or $TargetProjects.Count -eq 0) -and (-not (Test-Path $SolutionPath))) {
    throw "Solution file not found: $SolutionPath"
}

$msbuild  = Find-MSBuild
$inf2cat  = Find-WdkTool "inf2cat.exe"
$signtool = Find-WdkTool "signtool.exe"

Write-Stage "MSBuild       : $msbuild"
Write-Stage "Inf2Cat       : $inf2cat"
Write-Stage "SignTool      : $signtool"

New-Item -ItemType Directory -Path $OutDir -Force | Out-Null

# Step 1: Build requested .vcxproj project(s) or full solution via MSBuild
if (-not $SkipBuild) {
    if ($TargetProjects -and $TargetProjects.Count -gt 0) {
        foreach ($tp in $TargetProjects) {
            $projPath = if ([IO.Path]::IsPathRooted($tp)) { $tp } else { Join-Path $RepoRoot $tp }
            if (-not (Test-Path $projPath)) {
                throw "Requested target project not found: $projPath"
            }
            Write-Stage "Incremental MSBuild: $projPath ($Configuration|$Platform)..."
            $msbArgs = @(
                $projPath,
                "/t:Build",
                "/p:Configuration=$Configuration",
                "/p:Platform=$Platform",
                "/p:SignMode=Off",
                "/p:EnableInf2cat=false",
                "/m",
                "/nologo",
                "/v:minimal"
            )
            & $msbuild @msbArgs
            if ($LASTEXITCODE -ne 0) {
                throw "MSBuild failed for $projPath with exit code $LASTEXITCODE"
            }
        }
    } elseif (-not $BuildAgent) {
        Write-Stage "Building $SolutionPath ($Configuration|$Platform)..."
        $msbArgs = @(
            $SolutionPath,
            "/t:Build",
            "/p:Configuration=$Configuration",
            "/p:Platform=$Platform",
            "/p:SignMode=Off",
            "/p:EnableInf2cat=false",
            "/m",
            "/nologo",
            "/v:minimal"
        )
        & $msbuild @msbArgs
        if ($LASTEXITCODE -ne 0) {
            throw "MSBuild failed with exit code $LASTEXITCODE"
        }
    }
}

# Step 2: Ensure test-signing cert
$cerPath = Join-Path $OutDir "AsiWinTestCert.cer"
$certInfo = Ensure-TestCertificate -Subject $CertSubject -ExportCerPath $cerPath
$storeFlag = if ($certInfo.StoreLocation -like "Cert:\LocalMachine\*") { "/sm" } else { "" }

# Step 2b: Optionally build AsiWinAgent.exe using native ARM64 cl.exe
if ($BuildAgent) {
    $agentSrc = Join-Path $RepoRoot "tools\win_agent\AsiWinAgent.c"
    if (-not (Test-Path $agentSrc)) {
        throw "AsiWinAgent.c not found at: $agentSrc"
    }
    $agentOutDir = Join-Path $OutDir "AsiWinAgent"
    New-Item -ItemType Directory -Path $agentOutDir -Force | Out-Null
    $agentExe = Join-Path $agentOutDir "AsiWinAgent.exe"
    $agentObj = Join-Path $agentOutDir "AsiWinAgent.obj"
    $vcvars = Find-VcVarsAll
    $vcArch = if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64") { "arm64" } else { "amd64_arm64" }
    $clCmd = "call `"$vcvars`" $vcArch && cl.exe /nologo /O2 /W4 /MT /TC /DUNICODE /D_UNICODE `"$agentSrc`" /Fo`"$agentObj`" /Fe`"$agentExe`" /link /SUBSYSTEM:CONSOLE /MACHINE:ARM64 kernel32.lib advapi32.lib user32.lib"
    Write-Stage "Compiling AsiWinAgent.c -> $agentExe ($vcArch)..."
    & cmd.exe /c $clCmd
    if ($LASTEXITCODE -ne 0) {
        throw "cl.exe failed building AsiWinAgent.exe (exit $LASTEXITCODE)"
    }
    if (Test-Path $agentObj) { Remove-Item $agentObj -Force -ErrorAction SilentlyContinue }
    Assert-PeArm64 -ExePath $agentExe
    Write-Stage "Signing AsiWinAgent.exe (SHA-256)..."
    $agentSignArgs = @("sign", "/v", "/fd", "SHA256", "/s", "My", "/sha1", $certInfo.Thumbprint)
    if ($storeFlag) { $agentSignArgs += $storeFlag }
    $agentSignArgs += $agentExe
    & $signtool @agentSignArgs
    if ($LASTEXITCODE -ne 0) {
        throw "signtool failed for $agentExe (exit $LASTEXITCODE)"
    }
}

# Step 3: Stage, catalog (inf2cat), and SHA-256 test-sign each driver package
$driversRoot = Join-Path $RepoRoot "drivers"
if ($TargetProjects -and $TargetProjects.Count -gt 0) {
    $vcxprojs = @()
    foreach ($tp in $TargetProjects) {
        $projPath = if ([IO.Path]::IsPathRooted($tp)) { $tp } else { Join-Path $RepoRoot $tp }
        $vcxprojs += Get-Item -Path $projPath
    }
} elseif ($BuildAgent) {
    $vcxprojs = @()
} else {
    $vcxprojs = Get-ChildItem -Path $driversRoot -Filter "*.vcxproj" -Recurse -File | Sort-Object FullName
}
$packages = @()

foreach ($proj in $vcxprojs) {
    $meta = Get-ProjectMeta -VcxprojPath $proj.FullName
    $targetName = $meta.TargetName
    $projDir = $meta.ProjectDir

    # Skip user-mode DLL projects (e.g. AppleAgxVkIcd) that have no .inf/.sys kernel package
    if (-not $meta.InfFiles -or $meta.InfFiles.Count -eq 0) {
        Write-Stage "Skipping non-INF user-mode project '$targetName'"
        continue
    }

    # Locate built .sys under project output tree (or solution-level output dir)
    $sysFile = Get-ChildItem -Path $projDir -Filter "$targetName.sys" -Recurse -File |
        Sort-Object LastWriteTimeUtc -Descending |
        Select-Object -First 1
    if (-not $sysFile) {
        $sysFile = Get-ChildItem -Path $RepoRoot -Filter "$targetName.sys" -Recurse -File |
            Sort-Object LastWriteTimeUtc -Descending |
            Select-Object -First 1
    }

    if (-not $sysFile) {
        throw "Built driver binary '$targetName.sys' not found under $projDir"
    }

    $pkgDir = Join-Path $OutDir $targetName
    if (Test-Path $pkgDir) { Remove-Item -Path $pkgDir -Recurse -Force }
    New-Item -ItemType Directory -Path $pkgDir -Force | Out-Null

    $stagedSys = Join-Path $pkgDir "$targetName.sys"
    Copy-Item -Path $sysFile.FullName -Destination $stagedSys -Force

    $stagedInfs = @()
    $companionDllNames = @()
    foreach ($inf in $meta.InfFiles) {
        $dstInf = Join-Path $pkgDir $inf.Name
        Copy-Item -Path $inf.FullName -Destination $dstInf -Force
        $stagedInfs += $dstInf

        # Detect any companion user-mode DLLs referenced in [SourceDisksFiles] (e.g. AppleMediaMft.dll)
        $inSourceDisksFiles = $false
        foreach ($rawLine in (Get-Content -Path $inf.FullName)) {
            $line = ($rawLine -replace ';.*$', '').Trim()
            if (-not $line) { continue }
            if ($line -match '^\[(.+)\]$') {
                $inSourceDisksFiles = ($Matches[1].Trim().ToLowerInvariant() -eq 'sourcedisksfiles')
                continue
            }
            if ($inSourceDisksFiles -and $line -match '^([^\s=]+\.dll)\s*=') {
                $dllLeaf = $Matches[1].Trim()
                if ($companionDllNames -notcontains $dllLeaf) {
                    $companionDllNames += $dllLeaf
                }
            }
        }
    }

    # Stage and SHA-256 test-sign any companion ARM64 DLLs before running inf2cat
    $stagedDlls = @()
    $driverParentDir = Split-Path -Parent $projDir
    foreach ($dllName in $companionDllNames) {
        $dllFile = Get-ChildItem -Path $driverParentDir -Filter $dllName -Recurse -File -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTimeUtc -Descending |
            Select-Object -First 1
        if (-not $dllFile) {
            $dllFile = Get-ChildItem -Path $RepoRoot -Filter $dllName -Recurse -File -ErrorAction SilentlyContinue |
                Sort-Object LastWriteTimeUtc -Descending |
                Select-Object -First 1
        }
        if (-not $dllFile) {
            throw "Companion DLL '$dllName' referenced by $targetName INF not found under $driverParentDir"
        }
        $stagedDll = Join-Path $pkgDir $dllName
        Copy-Item -Path $dllFile.FullName -Destination $stagedDll -Force
        Assert-PeArm64 -ExePath $stagedDll
        Write-Stage "Signing companion $dllName (SHA-256)..."
        $dllSignArgs = @("sign", "/v", "/fd", "SHA256", "/s", "My", "/sha1", $certInfo.Thumbprint)
        if ($storeFlag) { $dllSignArgs += $storeFlag }
        $dllSignArgs += $stagedDll
        & $signtool @dllSignArgs
        if ($LASTEXITCODE -ne 0) {
            throw "signtool failed for $stagedDll (exit $LASTEXITCODE)"
        }
        $stagedDlls += $dllName
    }

    # Sign .sys first
    Write-Stage "Signing $targetName.sys (SHA-256)..."
    $signArgs = @("sign", "/v", "/fd", "SHA256", "/s", "My", "/sha1", $certInfo.Thumbprint)
    if ($storeFlag) { $signArgs += $storeFlag }
    $signArgs += $stagedSys
    & $signtool @signArgs
    if ($LASTEXITCODE -ne 0) {
        throw "signtool failed for $stagedSys (exit $LASTEXITCODE)"
    }

    # Generate .cat via inf2cat if INF exists
    $stagedCats = @()
    if ($stagedInfs.Count -gt 0) {
        Write-Stage "Running inf2cat for $targetName..."
        $catOk = $false
        foreach ($osList in @("10_GE_ARM64", "10_NI_ARM64", "10_VB_ARM64")) {
            & $inf2cat "/driver:$pkgDir" "/os:$osList" "/uselocaltime"
            if ($LASTEXITCODE -eq 0) {
                $catOk = $true
                break
            }
        }
        if (-not $catOk) {
            throw "inf2cat failed for $pkgDir across 10_GE_ARM64 / 10_NI_ARM64 / 10_VB_ARM64"
        }

        $cats = Get-ChildItem -Path $pkgDir -Filter "*.cat" -File
        foreach ($cat in $cats) {
            Write-Stage "Signing $($cat.Name) (SHA-256)..."
            $catSignArgs = @("sign", "/v", "/fd", "SHA256", "/s", "My", "/sha1", $certInfo.Thumbprint)
            if ($storeFlag) { $catSignArgs += $storeFlag }
            $catSignArgs += $cat.FullName
            & $signtool @catSignArgs
            if ($LASTEXITCODE -ne 0) {
                throw "signtool failed for $($cat.FullName) (exit $LASTEXITCODE)"
            }
            $stagedCats += $cat.Name
        }
    }

    $sysHash = (Get-FileHash -Path $stagedSys -Algorithm SHA256).Hash.ToLowerInvariant()
    $pkgEntry = [ordered]@{
        target_name = $targetName
        vcxproj     = $proj.FullName
        package_dir = $pkgDir
        sys_file    = "$targetName.sys"
        sys_bytes   = (Get-Item $stagedSys).Length
        sys_sha256  = $sysHash
        inf_files   = @($stagedInfs | ForEach-Object { Split-Path -Leaf $_ })
        cat_files   = $stagedCats
        signed      = $true
        cert_sha1   = $certInfo.Thumbprint
    }
    if ($stagedDlls.Count -gt 0) {
        $pkgEntry["dll_files"] = $stagedDlls
    }
    $packages += $pkgEntry
}

$manifestPath = Join-Path $OutDir "wdk_build_manifest.json"
$finalPackages = $packages
if ($MergeManifest -and (Test-Path $manifestPath)) {
    try {
        $prev = Get-Content -Path $manifestPath -Raw | ConvertFrom-Json
        $byName = [ordered]@{}
        foreach ($p in @($prev.packages)) {
            if ($p -and $p.target_name) { $byName[$p.target_name] = $p }
        }
        foreach ($p in $packages) {
            $byName[$p.target_name] = $p
        }
        $finalPackages = @($byName.Values)
    } catch {
        Write-Warning "Could not merge previous manifest; writing fresh manifest: $_"
    }
}

$manifest = [ordered]@{
    schema_version = 1
    tier           = "B-wdk-parallels-signed"
    generated_utc  = (Get-Date).ToUniversalTime().ToString("o")
    configuration  = $Configuration
    platform       = $Platform
    msbuild        = $msbuild
    inf2cat        = $inf2cat
    signtool       = $signtool
    cert_subject   = $CertSubject
    cert_thumbprint = $certInfo.Thumbprint
    cert_file      = "AsiWinTestCert.cer"
    package_count  = $finalPackages.Count
    packages       = $finalPackages
}

$manifestJson = ($manifest | ConvertTo-Json -Depth 6) + "`r`n"
[System.IO.File]::WriteAllText($manifestPath, $manifestJson, (New-Object System.Text.UTF8Encoding($false)))

Write-Stage "SUCCESS: Built, cataloged, and SHA-256 test-signed $($packages.Count) ARM64 WDK driver package(s) (manifest total=$($finalPackages.Count))."
Write-Stage "Manifest: $manifestPath"
