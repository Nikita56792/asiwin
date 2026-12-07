@echo off
setlocal enabledelayedexpansion

REM ============================================================================
REM AsiWin 4-Entry Brick-Proof BCD & 1-Shot Differencing VHDX Configurator
REM Works on live Windows 11 ARM64 AND offline WinPE (via /store & /sysroot).
REM
REM Entries configured:
REM   1. {default}      Golden OS (ems on, bootlog yes, testsigning on,
REM                     nointegritychecks on, hypervisorlaunchtype off)
REM   2. {asiwin-safe}  Safe Mode Minimal (safeboot minimal, ems on)
REM   3. {asiwin-kd}    Kernel Debug Serial COM1 (debug on, ems on)
REM   4. {vhdx-test}    Optional 1-Shot Differencing VHDX (/vhdx <path> [/oneshot])
REM Plus CrashControl: CrashDumpEnabled = 3 (256 KB Small Minidump), AutoReboot = 1
REM
REM Usage:
REM   setup_4entry_bcd.cmd
REM   setup_4entry_bcd.cmd /store S:\EFI\Microsoft\Boot\BCD /sysroot W:\Windows
REM   setup_4entry_bcd.cmd /vhdx C:\AsiWin\test_diff.vhdx /oneshot
REM ============================================================================

set "BCD_STORE="
set "SYSROOT="
set "VHDX_PATH="
set "DO_ONESHOT=0"
set "BOOT_TIMEOUT=5"
set "SAFE_DESC=AsiWin Safe Mode Minimal"
set "KD_DESC=AsiWin Kernel Debug COM1"
set "VHDX_DESC=AsiWin 1-Shot Diff-VHDX Test"
set "GUID_LOG=%TEMP%\asiwin_bcd_guids.txt"
if not exist "%TEMP%" set "GUID_LOG=X:\asiwin_bcd_guids.txt"

:parse_args
if "%~1"=="" goto :args_done
if /I "%~1"=="/store" (
    set "BCD_STORE=/store "%~2""
    shift
    shift
    goto :parse_args
)
if /I "%~1"=="/sysroot" (
    set "SYSROOT=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%~1"=="/vhdx" (
    set "VHDX_PATH=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%~1"=="/oneshot" (
    set "DO_ONESHOT=1"
    shift
    goto :parse_args
)
if /I "%~1"=="/timeout" (
    set "BOOT_TIMEOUT=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%~1"=="/?" goto :usage
if /I "%~1"=="-h" goto :usage
echo [BCD] WARN: Ignoring unknown argument: %~1
shift
goto :parse_args

:usage
echo Usage: setup_4entry_bcd.cmd [/store BCD_PATH] [/sysroot WIN_DIR] [/vhdx DIFF_VHDX] [/oneshot] [/timeout SEC]
endlocal & exit /b 0

:args_done
echo ========================================================================
echo  AsiWin 4-Entry Brick-Proof BCD Configurator
echo ========================================================================

REM ----------------------------------------------------------------------------
REM Step 1: Boot Manager, EMS/SAC COM1, and Kernel Debug Serial Settings
REM ----------------------------------------------------------------------------
echo [BCD 1/5] Configuring bootmgr, emssettings, and dbgsettings ...
bcdedit %BCD_STORE% /set {bootmgr} displaybootmenu yes
if errorlevel 1 goto :bcd_fail
bcdedit %BCD_STORE% /timeout %BOOT_TIMEOUT%
if errorlevel 1 goto :bcd_fail
bcdedit %BCD_STORE% /bootems {bootmgr} on
bcdedit %BCD_STORE% /emssettings emsport:1 emsbaudrate:115200
bcdedit %BCD_STORE% /dbgsettings serial debugport:1 baudrate:115200

REM ----------------------------------------------------------------------------
REM Step 2: Entry 1 - {default} Golden OS
REM ----------------------------------------------------------------------------
echo [BCD 2/5] Hardening {default} Golden OS entry ...
bcdedit %BCD_STORE% /set {default} ems on
if errorlevel 1 goto :bcd_fail
bcdedit %BCD_STORE% /set {default} bootlog yes
if errorlevel 1 goto :bcd_fail
bcdedit %BCD_STORE% /set {default} testsigning on
if errorlevel 1 goto :bcd_fail
bcdedit %BCD_STORE% /set {default} nointegritychecks on
if errorlevel 1 goto :bcd_fail
bcdedit %BCD_STORE% /set {default} hypervisorlaunchtype off
if errorlevel 1 goto :bcd_fail

REM ----------------------------------------------------------------------------
REM Step 3: Entry 2 - {asiwin-safe} Safe Mode Minimal + Entry 3 - Kernel Debug
REM ----------------------------------------------------------------------------
echo [BCD 3/5] Creating or updating Safe Mode and Kernel Debug entries ...

set "SAFE_GUID="
call :find_entry_by_desc "%SAFE_DESC%" SAFE_GUID
if not defined SAFE_GUID (
    for /f "tokens=2 delims={}" %%G in ('bcdedit %BCD_STORE% /copy {default} /d "%SAFE_DESC%"') do (
        set "SAFE_GUID={%%G}"
    )
)
if not defined SAFE_GUID (
    echo [BCD] ERROR: Failed to create or locate Safe Mode entry
    goto :bcd_fail
)
echo [BCD] Safe Mode entry GUID = %SAFE_GUID%
bcdedit %BCD_STORE% /set %SAFE_GUID% safeboot minimal
if errorlevel 1 goto :bcd_fail
bcdedit %BCD_STORE% /set %SAFE_GUID% ems on
if errorlevel 1 goto :bcd_fail
bcdedit %BCD_STORE% /set %SAFE_GUID% bootlog yes
bcdedit %BCD_STORE% /set %SAFE_GUID% testsigning on
bcdedit %BCD_STORE% /set %SAFE_GUID% nointegritychecks on
bcdedit %BCD_STORE% /set %SAFE_GUID% hypervisorlaunchtype off

set "KD_GUID="
call :find_entry_by_desc "%KD_DESC%" KD_GUID
if not defined KD_GUID (
    for /f "tokens=2 delims={}" %%G in ('bcdedit %BCD_STORE% /copy {default} /d "%KD_DESC%"') do (
        set "KD_GUID={%%G}"
    )
)
if defined KD_GUID (
    echo [BCD] Kernel Debug entry GUID = %KD_GUID%
    bcdedit %BCD_STORE% /set %KD_GUID% debug on
    bcdedit %BCD_STORE% /set %KD_GUID% ems on
    bcdedit %BCD_STORE% /set %KD_GUID% bootlog yes
    bcdedit %BCD_STORE% /set %KD_GUID% testsigning on
    bcdedit %BCD_STORE% /set %KD_GUID% nointegritychecks on
    bcdedit %BCD_STORE% /set %KD_GUID% hypervisorlaunchtype off
)

REM ----------------------------------------------------------------------------
REM Step 4: CrashControl - 256 KB Small Minidump (CrashDumpEnabled = 3)
REM ----------------------------------------------------------------------------
echo [BCD 4/5] Configuring CrashControl CrashDumpEnabled=3 256KB Small Minidump ...
if defined SYSROOT (
    set "OFF_HIVE=%SYSROOT%\System32\config\SYSTEM"
    if not exist "!OFF_HIVE!" (
        echo [BCD] ERROR: Offline SYSTEM hive not found at !OFF_HIVE!
        goto :bcd_fail
    )
    reg load HKLM\ASIWIN_OFFSYS "!OFF_HIVE!"
    if errorlevel 1 goto :bcd_fail
    call :apply_crashcontrol "HKLM\ASIWIN_OFFSYS\ControlSet001\Control\CrashControl"
    set "CC_RC=!ERRORLEVEL!"
    reg unload HKLM\ASIWIN_OFFSYS
    if not "!CC_RC!"=="0" goto :bcd_fail
) else (
    call :apply_crashcontrol "HKLM\SYSTEM\CurrentControlSet\Control\CrashControl"
    if errorlevel 1 goto :bcd_fail
)

REM ----------------------------------------------------------------------------
REM Step 5: Optional Entry 4 - {vhdx-test} 1-Shot Differencing VHDX Helper
REM ----------------------------------------------------------------------------
set "VHDX_GUID="
if defined VHDX_PATH (
    echo [BCD 5/5] Configuring 1-Shot Differencing VHDX entry ...
    set "VHD_SPEC=%VHDX_PATH%"
    if not "!VHD_SPEC:~0,1!"=="[" (
        set "VHD_DRV=!VHD_SPEC:~0,2!"
        set "VHD_REL=!VHD_SPEC:~2!"
        set "VHD_SPEC=[!VHD_DRV!]!VHD_REL!"
    )
    call :find_entry_by_desc "%VHDX_DESC%" VHDX_GUID
    if not defined VHDX_GUID (
        for /f "tokens=2 delims={}" %%G in ('bcdedit %BCD_STORE% /copy {default} /d "%VHDX_DESC%"') do (
            set "VHDX_GUID={%%G}"
        )
    )
    if not defined VHDX_GUID (
        echo [BCD] ERROR: Failed to create or locate VHDX test entry
        goto :bcd_fail
    )
    echo [BCD] VHDX Test entry GUID = !VHDX_GUID! target = vhd=!VHD_SPEC!
    bcdedit %BCD_STORE% /set !VHDX_GUID! device "vhd=!VHD_SPEC!"
    if errorlevel 1 goto :bcd_fail
    bcdedit %BCD_STORE% /set !VHDX_GUID! osdevice "vhd=!VHD_SPEC!"
    if errorlevel 1 goto :bcd_fail
    bcdedit %BCD_STORE% /set !VHDX_GUID! detecthal on
    bcdedit %BCD_STORE% /set !VHDX_GUID! ems on
    bcdedit %BCD_STORE% /set !VHDX_GUID! bootlog yes
    bcdedit %BCD_STORE% /set !VHDX_GUID! testsigning on
    bcdedit %BCD_STORE% /set !VHDX_GUID! nointegritychecks on
    bcdedit %BCD_STORE% /set !VHDX_GUID! hypervisorlaunchtype off
    if "!DO_ONESHOT!"=="1" (
        echo [BCD] Arming 1-shot bootsequence for !VHDX_GUID! ...
        bcdedit %BCD_STORE% /bootsequence !VHDX_GUID!
        if errorlevel 1 goto :bcd_fail
    )
) else (
    echo [BCD 5/5] Skipping optional /vhdx entry - pass /vhdx PATH [/oneshot] to arm
)

REM Record discovered GUIDs for host automation
(
    echo SAFE_GUID=%SAFE_GUID%
    echo KD_GUID=%KD_GUID%
    echo VHDX_GUID=%VHDX_GUID%
) > "%GUID_LOG%"

echo.
echo [BCD] Verification summary:
bcdedit %BCD_STORE% /enum
echo [BCD] SUCCESS: 4-Entry Brick-Proof BCD configuration complete.
endlocal & exit /b 0

:apply_crashcontrol
set "CC_KEY=%~1"
reg add "%CC_KEY%" /v CrashDumpEnabled /t REG_DWORD /d 3 /f
if errorlevel 1 exit /b 1
reg add "%CC_KEY%" /v MinidumpDir /t REG_EXPAND_SZ /d "%%SystemRoot%%\Minidump" /f
if errorlevel 1 exit /b 1
reg add "%CC_KEY%" /v AutoReboot /t REG_DWORD /d 1 /f
if errorlevel 1 exit /b 1
reg add "%CC_KEY%" /v Overwrite /t REG_DWORD /d 1 /f
if errorlevel 1 exit /b 1
reg add "%CC_KEY%" /v LogEvent /t REG_DWORD /d 1 /f
if errorlevel 1 exit /b 1
exit /b 0

:find_entry_by_desc
set "WANT_DESC=%~1"
set "OUT_VAR=%~2"
set "CUR_ID="
set "FOUND_ID="
for /f "tokens=1,* delims= " %%A in ('bcdedit %BCD_STORE% /enum osloader') do (
    if /I "%%A"=="identifier" set "CUR_ID=%%B"
    if /I "%%A"=="description" (
        if /I "%%B"=="%WANT_DESC%" set "FOUND_ID=!CUR_ID!"
    )
)
set "%OUT_VAR%=%FOUND_ID%"
exit /b 0

:bcd_fail
echo [BCD] ERROR: BCD or CrashControl configuration failed.
endlocal & exit /b 1
