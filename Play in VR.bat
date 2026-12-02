@echo off
rem Rally de Europe VR: start SteamVR (OpenXR) first, with the headset on. Play with a pad (DualSense or XInput);
rem without a pad the VR controllers are used.
cd /d "%~dp0"
set EXE=rdevr.exe
if not exist "%EXE%" set EXE=build\Release\rdevr.exe
if not exist "%EXE%" (
    echo rdevr.exe not found
    pause
    exit /b 1
)
start "" "%EXE%" --vr
