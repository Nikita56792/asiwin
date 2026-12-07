<#
.SYNOPSIS
    Build Native Windows 11 ARM64 asiwin_diag.exe (static /MT, zero CRT DLL dependencies)
    using Visual Studio 2022 ARM64 cl.exe inside the Parallels WDK VM.

.DESCRIPTION
    Locates VS2022 vcvarsall.bat via vswhere.exe (or standard installation paths),
    initializes the ARM64 native/cross C/C++ build environment, compiles
    asiwin_diag.c with `/O2 /W4 /MT`, links ONLY standard Windows SDK ARM64
    libraries (`kernel32.lib setupapi.lib cfgmgr32.lib hid.lib user32.lib advapi32.lib`),
    and verifies the output PE machine type is ARM64 (0xAA64).

.EXAMPLE
    powershell.exe -ExecutionPolicy Bypass -File .\build_diag_arm64.ps1
    powershell.exe -ExecutionPolicy Bypass -File .\build_diag_arm64.ps1 -OutDir "C:\AsiWinBuild\winpe-diag"
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $false)]
    [string]$SourceDir = $PSScriptRoot,

    [Parameter(Mandatory = $false)]
    [string]$OutDir = $PSScriptRoot,

    [Parameter(Mandatory = $false)]
    [switch]$WarningsAsErrors
)

$ErrorActionPreference = "Stop"

function Write-Stage([string]$Msg) {
    Write-Host "[AsiWin-Diag-Build] $Msg" -ForegroundColor Cyan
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
    throw "VS2022 vcvarsall.bat not found. Install Visual Studio 2022 with C++ ARM64 build tools."
}

function Assert-PeArm64([string]$ExePath) {
    $bytes = [System.IO.File]::ReadAllBytes($ExePath)
    if ($bytes.Length -lt 0x100) {
        throw "Output binary too small: $ExePath"
    }
    if ($bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) {
        throw "Output binary is not a valid MZ PE image: $ExePath"
    }
    $peOff = [System.BitConverter]::ToInt32($bytes, 0x3C)
    if ($peOff -le 0 -or ($peOff + 6) -gt $bytes.Length) {
        throw "Invalid PE header offset in $ExePath"
    }
    if ($bytes[$peOff] -ne 0x50 -or $bytes[$peOff + 1] -ne 0x45 -or
        $bytes[$peOff + 2] -ne 0x00 -or $bytes[$peOff + 3] -ne 0x00) {
        throw "Missing PE signature in $ExePath"
    }
    $machine = [System.BitConverter]::ToUInt16($bytes, $peOff + 4)
    if ($machine -ne 0xAA64) {
        throw ("Unexpected PE machine type 0x{0:X4} (expected 0xAA64 ARM64) in {1}" -f $machine, $ExePath)
    }
}

$srcFile = Join-Path $SourceDir "asiwin_diag.c"
if (-not (Test-Path $srcFile)) {
    throw "Source file not found: $srcFile"
}

if (-not (Test-Path $OutDir)) {
    New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
}

$vcvars = Find-VcVarsAll
Write-Stage "Found vcvarsall.bat: $vcvars"

# Prefer native ARM64 host->ARM64 target on Parallels ARM64 VM, fallback to amd64_arm64
$vcArch = if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64") { "arm64" } else { "amd64_arm64" }
Write-Stage "Target environment: $vcArch"

$outExe = Join-Path $OutDir "asiwin_diag.exe"
$objFile = Join-Path $OutDir "asiwin_diag.obj"

$wxFlag = if ($WarningsAsErrors) { "/WX" } else { "" }
$libs = "kernel32.lib setupapi.lib cfgmgr32.lib hid.lib user32.lib advapi32.lib"

$cmdLine = "call `"$vcvars`" $vcArch && cl.exe /nologo /O2 /W4 $wxFlag /MT /TC /DUNICODE /D_UNICODE /I`"$SourceDir`" `"$srcFile`" /Fo`"$objFile`" /Fe`"$outExe`" /link /SUBSYSTEM:CONSOLE /MACHINE:ARM64 $libs"
Write-Stage "Compiling asiwin_diag.c -> $outExe"
& cmd.exe /c $cmdLine
if ($LASTEXITCODE -ne 0) {
    throw "cl.exe build failed with exit code $LASTEXITCODE"
}

if (Test-Path $objFile) {
    Remove-Item $objFile -Force -ErrorAction SilentlyContinue
}

Assert-PeArm64 -ExePath $outExe
$fi = Get-Item $outExe
Write-Stage ("SUCCESS: Built ARM64 PE {0} ({1} bytes, static /MT)" -f $fi.FullName, $fi.Length)
