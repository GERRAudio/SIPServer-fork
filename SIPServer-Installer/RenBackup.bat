@echo off

echo Finalizing backup... Please do not close this window.
sc failure SIPServer reset=259100 actions=restart/10000
CD /D %1
rem 2026-12-24 (TODO 15): the date comes from PowerShell. WMIC is not on Windows Server 2025, so the backup was named
rem SIPServer_--_ (or left as SIPServerTemp and overwritten by the next install). Only the newest 3 dated backups are kept
rem (each is a full copy of the SIPServer folder, 1-2 GB): the one just made and the 2 newest others. Nothing is
rem deleted when no new backup was made (fresh install, uninstall).
SET STAMP=
FOR /F %%T IN ('powershell -NoProfile -NonInteractive -Command "Get-Date -Format yyyy-MM-dd_HH.mm.ss"') DO SET STAMP=%%T
IF "%STAMP%"=="" SET STAMP=%RANDOM%

REN "%~1\SIPServerTemp" SIPServer_%STAMP% 2>NUL >NUL

IF EXIST "%~1\SIPServer_%STAMP%" powershell -NoProfile -NonInteractive -Command "Get-ChildItem -LiteralPath '%~1' -Directory -Filter 'SIPServer_20*' | Where-Object { $_.Name -ne 'SIPServer_%STAMP%' } | Sort-Object CreationTime -Descending | Select-Object -Skip 2 | Remove-Item -Recurse -Force -ErrorAction SilentlyContinue" 2>NUL >NUL

ECHO Done.