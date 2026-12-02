@echo off
rem Rally de Europe in a window on the desktop (pad or keyboard)
cd /d "%~dp0"
set EXE=rdevr.exe
if not exist "%EXE%" set EXE=build\Release\rdevr.exe
if not exist "%EXE%" (
    echo rdevr.exe not found
    pause
    exit /b 1
)
start "" "%EXE%"
