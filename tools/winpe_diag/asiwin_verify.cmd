@echo off
setlocal enabledelayedexpansion

REM ============================================================================
REM AsiWin Native ARM64 WinPE Automated Hardware Verification Runner
REM Runs drvload for AppleCamera/AppleWlanBt, asiwin_diag.exe --all,
REM pnputil /enum-devices /problem, pnputil /enum-devices /connected, and diskpart
REM list disk, capturing combined output to X:\asiwin_verify_full.log and COM1.
REM ============================================================================

set "LOGFILE=X:\asiwin_verify_full.log"
if not exist X:\ set "LOGFILE=%~dp0asiwin_verify_full.log"

set "DP_SCRIPT=%TEMP%\asiwin_list_disk.txt"
if not exist "%TEMP%" set "DP_SCRIPT=X:\asiwin_list_disk.txt"

set "DIAG_EXE=%~dp0asiwin_diag.exe"
if not exist "%DIAG_EXE%" if exist "X:\Windows\System32\asiwin_diag.exe" set "DIAG_EXE=X:\Windows\System32\asiwin_diag.exe"
if not exist "%DIAG_EXE%" set "DIAG_EXE=asiwin_diag.exe"

set "HAS_COM1=0"
mode COM1: BAUD=115200 PARITY=n DATA=8 STOP=1 >nul 2>&1
if "%ERRORLEVEL%"=="0" set "HAS_COM1=1"

echo ======================================================================== > "%LOGFILE%"
echo  AsiWin WinPE Full Hardware Verification Log >> "%LOGFILE%"
echo  Date: %DATE% %TIME% >> "%LOGFILE%"
echo ======================================================================== >> "%LOGFILE%"

REM WinPE setup.exe only runs DiInstallDevice for boot/setup classes (SCSI, HID, System, MEDIA),
REM leaving Camera and Net devices unconfigured [0x12 - 0xC0000493]. Load AppleCamera and
REM AppleWlanBt INFs on demand via drvload so all hardware can be live-verified in WinPE.
echo [ASIWIN-VERIFY] Ensuring AppleCamera and AppleWlanBt INFs are loaded via drvload ...
echo [ASIWIN-VERIFY] Ensuring AppleCamera and AppleWlanBt INFs are loaded via drvload ... >> "%LOGFILE%"
set "DRVLOAD_FOUND=0"
for /D %%D in ("X:\Windows\System32\DriverStore\FileRepository\applecamera.inf_*" "X:\Windows\System32\DriverStore\FileRepository\applewlanbt.inf_*") do (
    for %%F in ("%%~D\*.inf") do (
        set "DRVLOAD_FOUND=1"
        echo [ASIWIN-VERIFY] drvload "%%~F"
        echo [ASIWIN-VERIFY] drvload "%%~F" >> "%LOGFILE%"
        drvload "%%~F" >> "%LOGFILE%" 2>&1
        set "DL_RC=!ERRORLEVEL!"
        echo [ASIWIN-VERIFY] drvload "%%~F" rc=!DL_RC!
        echo [ASIWIN-VERIFY] drvload "%%~F" rc=!DL_RC! >> "%LOGFILE%"
    )
)
if "!DRVLOAD_FOUND!"=="0" (
    echo [ASIWIN-VERIFY] WARN: No AppleCamera or AppleWlanBt INF matched in DriverStore FileRepository
    echo [ASIWIN-VERIFY] WARN: No AppleCamera or AppleWlanBt INF matched in DriverStore FileRepository >> "%LOGFILE%"
)

echo [ASIWIN-VERIFY] Running %DIAG_EXE% --all ...
echo [ASIWIN-VERIFY] Running %DIAG_EXE% --all ... >> "%LOGFILE%"
"%DIAG_EXE%" --all >> "%LOGFILE%" 2>&1
set "DIAG_RC=%ERRORLEVEL%"

echo. >> "%LOGFILE%"
echo ======================================================================== >> "%LOGFILE%"
echo  [EXTRA 1/3] pnputil /enum-devices /problem >> "%LOGFILE%"
echo ======================================================================== >> "%LOGFILE%"
echo [ASIWIN-VERIFY] Capturing pnputil /enum-devices /problem ...
pnputil /enum-devices /problem >> "%LOGFILE%" 2>&1

echo. >> "%LOGFILE%"
echo ======================================================================== >> "%LOGFILE%"
echo  [EXTRA 2/3] pnputil /enum-devices /connected >> "%LOGFILE%"
echo ======================================================================== >> "%LOGFILE%"
echo [ASIWIN-VERIFY] Capturing pnputil /enum-devices /connected ...
pnputil /enum-devices /connected >> "%LOGFILE%" 2>&1

echo. >> "%LOGFILE%"
echo ======================================================================== >> "%LOGFILE%"
echo  [EXTRA 3/3] diskpart list disk >> "%LOGFILE%"
echo ======================================================================== >> "%LOGFILE%"
echo [ASIWIN-VERIFY] Capturing diskpart list disk ...
(
    echo list disk
    echo exit
) > "%DP_SCRIPT%"
diskpart /s "%DP_SCRIPT%" >> "%LOGFILE%" 2>&1
del /f /q "%DP_SCRIPT%" >nul 2>&1

echo. >> "%LOGFILE%"
echo [ASIWIN-VERIFY] Complete (asiwin_diag rc=%DIAG_RC%) Log=%LOGFILE% >> "%LOGFILE%"
echo [ASIWIN-VERIFY] Complete (asiwin_diag rc=%DIAG_RC%) Log=%LOGFILE%

if "%HAS_COM1%"=="1" (
    echo [ASIWIN-VERIFY] Streaming pnputil/diskpart tail to \\.\COM1 ...
    type "%LOGFILE%" > \\.\COM1 2>nul
)

endlocal & exit /b %DIAG_RC%
