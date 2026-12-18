@echo off
setlocal enabledelayedexpansion
echo ========================================================================
echo  AsiWin Wave23 End-to-End Hardware Media ^& Radio Test
echo  0. Load WinPE on-demand Camera ^& Wi-Fi/BT drivers via drvload
echo  1. Standard 11-module PnP ^& hardware baseline (asiwin_diag --all)
echo  2. 15s Music ("cold air" @ 60%%) + Simultaneous 3-Mic AOP Recording
echo  3. Camera ISP Hardware Probe ^& Photo/Video Capture
echo  4. Wi-Fi 6 Scan ^& Connect to ASIWIN-TEST-AP + Bluetooth Scan
echo ========================================================================
echo.

echo [Step 0/2] Loading AppleCamera and AppleWlanBt INFs via drvload ...
for /D %%D in ("X:\Windows\System32\DriverStore\FileRepository\applecamera.inf_*" "X:\Windows\System32\DriverStore\FileRepository\applewlanbt.inf_*") do (
    for %%F in ("%%~D\*.inf") do (
        echo [ASIWIN-HWTEST] drvload "%%~F"
        drvload "%%~F"
    )
)
echo.

echo [Step 1/2] Running baseline 11-module hardware diagnostics ...
X:\Windows\System32\asiwin_diag.exe --all --no-tone
echo.

echo [Step 2/2] Starting 15s Music Playback + Mic Recording + Camera + Wi-Fi/BT...
X:\Windows\System32\asiwin_diag.exe --hw-media-test --wav X:\Windows\Media\cold_air_15s.wav --volume 60 --wifi-ssid ASIWIN-TEST-AP --hold-ram
endlocal
