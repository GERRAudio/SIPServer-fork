<#
.SYNOPSIS
    SIPServer setup launcher (2026-12-24). Fixes what a bad earlier install can leave behind, then runs the MSI next to it.

.DESCRIPTION
    1. Windows' cached copy of the installed SIPServer package missing or damaged (setup then fails with "network
       resource unavailable"): re-caches it with "msiexec /fv" from a matching MSI in this folder or below it.
    2. Pending reboot: reported (setup may then need a reboot).
    3. Free disk: the upgrade backs up the whole SIPServer folder; stops if there is not enough room.
    4. A half-made backup (C:\inetpub\SIPServerTemp) from an earlier failed upgrade: renamed out of the way.
    5. SIPServer and VoskASR: stopped and waited for; leftover processes ended (no "files in use").
    6. Runs the MSI (normal setup pages), logging to C:\inetpub\SIPServerConfigBackup\install_<date>.log.
    7. Setup cancelled or failed: the services are started again and the log's error lines are shown.
    Extra arguments go to msiexec, e.g.  -MsiArgs '/qn OVERWRITE_VOSKCONF=1 CEDAR_DNS=keep'
#>
param(
    [string]$Msi = '',
    [string]$MsiArgs = ''
)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$upgradeCode = '{905A0200-CF4C-4FBD-8D36-2A8EA564C8C4}'
$appRoot = 'C:\inetpub'
$app = Join-Path $appRoot 'SIPServer'
$logDir = Join-Path $appRoot 'SIPServerConfigBackup'
function Say([string]$t, [string]$c = 'Gray') { Write-Host $t -ForegroundColor $c }
$quiet = $MsiArgs -match '/q'
function Stop-Here([string]$t) { Say ""; Say "STOPPED: $t" Red; Say ""; if (-not $quiet) { Read-Host 'Press Enter to close' | Out-Null }; exit 1 }

if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Stop-Here 'run this as administrator (right-click "Install SIPServer.cmd", Run as administrator).'
}
if (-not $Msi) {
    $Msi = Get-ChildItem -LiteralPath $here -Filter 'SIPServer_Installer_v*.msi' | Sort-Object { [version]($_.BaseName -replace '^.*_v', '') } -Descending | Select-Object -First 1 -ExpandProperty FullName
}
if (-not $Msi -or -not (Test-Path -LiteralPath $Msi)) { Stop-Here "no SIPServer_Installer_v*.msi next to this script ($here)." }
Say "SIPServer setup: $Msi" White
# Files extracted from an e-mailed zip carry the internet mark: unblock them (no prompts, scripts not refused)
Get-ChildItem -LiteralPath (Split-Path -Parent $here) -Recurse -File -ErrorAction SilentlyContinue | Unblock-File -ErrorAction SilentlyContinue

$wi = New-Object -ComObject WindowsInstaller.Installer
function Get-MsiProp([string]$path, [string]$prop) {
    try {
        $db = $wi.GetType().InvokeMember('OpenDatabase', 'InvokeMethod', $null, $wi, @($path, 0))
        $v = $db.GetType().InvokeMember('OpenView', 'InvokeMethod', $null, $db, @("SELECT Value FROM Property WHERE Property='$prop'"))
        $v.GetType().InvokeMember('Execute', 'InvokeMethod', $null, $v, $null)
        $r = $v.GetType().InvokeMember('Fetch', 'InvokeMethod', $null, $v, $null)
        $val = if ($r) { $r.GetType().InvokeMember('StringData', 'GetProperty', $null, $r, 1) } else { '' }
        $v.GetType().InvokeMember('Close', 'InvokeMethod', $null, $v, $null) | Out-Null
        return $val
    } catch { return '' }
}

# --- 1. Installed SIPServer and its cached package ------------------------------------------------------------
$installed = @($wi.GetType().InvokeMember('RelatedProducts', 'GetProperty', $null, $wi, @($upgradeCode)))
foreach ($pc in $installed) {
    # The installer file name carries the release (1.21, 1.24...); VersionString is the engine version (1.10.17)
    $ver = ''; try { $ver = $wi.GetType().InvokeMember('ProductInfo', 'GetProperty', $null, $wi, @($pc, 'PackageName')) } catch { }
    if (-not $ver) { $ver = $wi.GetType().InvokeMember('ProductInfo', 'GetProperty', $null, $wi, @($pc, 'VersionString')) }
    $pkg = ''; try { $pkg = $wi.GetType().InvokeMember('ProductInfo', 'GetProperty', $null, $wi, @($pc, 'LocalPackage')) } catch { }
    $ok = $pkg -and (Test-Path -LiteralPath $pkg) -and ((Get-MsiProp $pkg 'ProductCode') -eq $pc)
    if ($ok) { Say "Installed: SIPServer ($ver) - cached setup package OK."; continue }
    Say "Installed: SIPServer ($ver) - Windows' cached copy of its setup package is missing or damaged. Repairing it..." Yellow
    # this folder and the package folder around it (e.g. "Only if SIPServer setup fails")
    $match = Get-ChildItem -LiteralPath (Split-Path -Parent $here) -Filter '*.msi' -Recurse -ErrorAction SilentlyContinue |
             Where-Object { (Get-MsiProp $_.FullName 'ProductCode') -eq $pc } | Select-Object -First 1
    if (-not $match) {
        Stop-Here "the setup file that was used ($ver) to install this server is needed to repair it. Copy that exact MSI into $here and run this again."
    }
    $p = Start-Process msiexec.exe -ArgumentList "/fv `"$($match.FullName)`" /qn /l*v `"$env:TEMP\SIPServer_recache.log`"" -Wait -PassThru
    $pkg = ''; try { $pkg = $wi.GetType().InvokeMember('ProductInfo', 'GetProperty', $null, $wi, @($pc, 'LocalPackage')) } catch { }
    if ($p.ExitCode -ne 0 -or -not ($pkg -and (Test-Path -LiteralPath $pkg))) { Stop-Here "repair of the cached package failed (msiexec exit $($p.ExitCode); log $env:TEMP\SIPServer_recache.log)." }
    Say "  Repaired from $($match.Name)." Green
}
if (-not $installed.Count) { Say 'No SIPServer installed yet: new installation.' }

# --- 2. Pending reboot ---------------------------------------------------------------------------------------
$pending = (Test-Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Component Based Servicing\RebootPending') -or
           (Test-Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\WindowsUpdate\Auto Update\RebootRequired')
if ($pending) { Say 'NOTE: Windows has a reboot pending. Setup should still work; reboot afterwards if it asks.' Yellow }

# --- 3. Free disk --------------------------------------------------------------------------------------------
$need = 2GB
if (Test-Path -LiteralPath $app) {
    $need += (Get-ChildItem -LiteralPath $app -Recurse -File -Force -ErrorAction SilentlyContinue | Measure-Object Length -Sum).Sum
}
$free = (New-Object IO.DriveInfo([IO.Path]::GetPathRoot($appRoot))).AvailableFreeSpace
if ($free -lt $need) {
    Stop-Here ("not enough disk space on {0}: {1:N1} GB free, about {2:N1} GB needed (backup of the SIPServer folder + setup). Delete old C:\inetpub\SIPServer_20* backups or logs and run this again." -f [IO.Path]::GetPathRoot($appRoot), ($free / 1GB), ($need / 1GB))
}
Say ("Disk: {0:N1} GB free, about {1:N1} GB needed - OK." -f ($free / 1GB), ($need / 1GB))

# --- 4. Backup folder left by an earlier upgrade ------------------------------------------------------------
# Older versions' backup step could not name its folder on Windows Server 2025 (no WMIC), or an upgrade stopped
# half-way: either way C:\inetpub\SIPServerTemp is left. Give it a dated name so this upgrade's backup starts clean.
$temp = Join-Path $appRoot 'SIPServerTemp'
if (Test-Path -LiteralPath $temp) {
    $to = "SIPServer_$((Get-Item -LiteralPath $temp).LastWriteTime.ToString('yyyy-MM-dd_HH.mm.ss'))_earlier"
    Rename-Item -LiteralPath $temp -NewName $to
    Say "Found a backup folder left by an earlier upgrade: renamed to $appRoot\$to (delete it when no longer needed)." Yellow
}

# --- 5. Stop the services and leftover processes -------------------------------------------------------------
$svcs = @('SIPServer', 'SIP Server', 'VoskASR') | ForEach-Object { Get-Service -Name $_ -ErrorAction SilentlyContinue } | Where-Object { $_ }
$wasRunning = @($svcs | Where-Object { $_.Status -eq 'Running' } | ForEach-Object { $_.Name })
Say 'Stopping SIPServer and VoskASR (calls drop now)...'
foreach ($s in $svcs) {
    if ($s.Status -ne 'Stopped') {
        Stop-Service -Name $s.Name -Force -ErrorAction SilentlyContinue
        try { $s.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(60)) } catch { }
    }
}
Get-Process -Name SIPServer, vosk_server, gst-ptp-helper -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Seconds 1

# --- 6. Run setup --------------------------------------------------------------------------------------------
New-Item -ItemType Directory -Path $logDir -Force | Out-Null
$log = Join-Path $logDir "install_$(Get-Date -Format 'yyyy-MM-dd_HH.mm.ss').log"
Say "Running setup (log: $log)..." White
$p = Start-Process msiexec.exe -ArgumentList "/i `"$Msi`" /l*v `"$log`" $MsiArgs" -Wait -PassThru
$code = $p.ExitCode

# --- 7. Result -----------------------------------------------------------------------------------------------
switch ($code) {
    0 { Say 'Setup finished.' Green }
    3010 { Say 'Setup finished. Windows asks for a reboot to complete it: reboot when convenient.' Yellow }
    1602 { Say 'Setup was cancelled. Nothing was changed.' Yellow }
    default {
        Say "Setup FAILED (exit $code). Log: $log" Red
        if (Test-Path -LiteralPath $log) {
            $lines = Get-Content -LiteralPath $log -Encoding Unicode -ErrorAction SilentlyContinue
            $i = ($lines | Select-String -Pattern 'Return value 3' -SimpleMatch | Select-Object -First 1).LineNumber
            if ($i) { $lines[[math]::Max(0, $i - 25)..($i - 1)] | Where-Object { $_ -match 'error|failed|1603|1612|1714|network' } | Select-Object -Last 8 | ForEach-Object { Say "  $_" Red } }
        }
    }
}
# The previous version's backup step runs during the upgrade; before 1.24 it could not name its folder on Windows
# Server 2025, so this upgrade's backup may still be called SIPServerTemp: name it now.
if ($code -in 0, 3010 -and (Test-Path -LiteralPath $temp)) {
    $to = "SIPServer_$(Get-Date -Format 'yyyy-MM-dd_HH.mm.ss')"
    try { Rename-Item -LiteralPath $temp -NewName $to; Say "Backup of the previous version: $appRoot\$to" } catch { Say "Backup of the previous version: $temp" }
}
# Whatever the result (failed, cancelled, or nothing to do): a service that was running before is running again.
$restarted = @()
foreach ($n in $wasRunning) {
    $s = Get-Service -Name $n -ErrorAction SilentlyContinue
    if ($s -and $s.Status -ne 'Running') { Start-Service -Name $n -ErrorAction SilentlyContinue; $restarted += $n }
}
if ($restarted.Count) { Say "Services started again: $($restarted -join ', ')." }
Get-Service -Name SIPServer, VoskASR -ErrorAction SilentlyContinue | ForEach-Object { Say ("  {0,-10} {1}" -f $_.Name, $_.Status) }
$sum = Join-Path $logDir 'InstallSummary.txt'
if ($code -in 0, 3010 -and (Test-Path -LiteralPath $sum)) { Say "Installation summary: $sum" }
Say ""
if (-not $quiet) { Read-Host 'Press Enter to close' | Out-Null }
exit $code
