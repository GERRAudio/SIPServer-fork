@echo off
rem SIPServer setup launcher: checks for problems left by earlier installs, then runs the MSI in this folder.
net session >NUL 2>&1
if errorlevel 1 (
    echo Asking for administrator rights...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0Install-SIPServer.ps1" %*
